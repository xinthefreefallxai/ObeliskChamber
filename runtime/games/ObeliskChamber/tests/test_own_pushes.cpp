// SPDX-License-Identifier: GPL-3.0-or-later
// Who pushes plants aside: the game's list, and our map of the ground that remembers it for a moment.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "ObeliskChamber_own_pushes.h"
#include "nxrt/config.h"
#include "nxrt/memory.h"
#include "own/own_pushes.h"
#include "test_framework.h"

#include <condition_variable>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
NXTEST_GROUP(gfx_own_renderer)

using namespace nxrt;
namespace reading = games::ObeliskChamber::own_read;
using Packed = own::PushMap::Packed;

namespace {
own::PlantPushes one_push(float x, float z, float corner = -13) {
    own::PlantPushes p;
    p.count = 1;
    p.points[0] = {x, 2, z, 0.4f};
    p.corner[0] = p.corner[1] = corner;
    p.adds = 1;
    return p;
}
struct Copy {
    std::vector<Packed> cells = std::vector<Packed>(256 * 256);
    own::PushMap::Filled filled;
    Packed at(const own::PushMap& map, float x, float z) {
        map.write(cells.data(), filled);
        return cells[static_cast<size_t>(static_cast<int>(std::floor(z * 10)) & 255) * 256 + (static_cast<int>(std::floor(x * 10)) & 255)];
    }
};
}  // namespace

NXTEST(push_map) {
    own::PushMap map;
    auto copy = std::make_unique<Copy>();
    CHECK(!map.any());
    own::PlantPushes p = one_push(1.05f, -2.05f);
    map.step(p);
    CHECK(map.any());
    constexpr float kHere = 1024 * (1 - 0.2f / 0.45f);     // 20 cm to the right, in a square of nine cells of 10 cm
    Packed c = copy->at(map, 1.25f, -2.05f);
    CHECK(std::abs(c.way[0] - kHere) <= 2 && std::abs(c.way[1]) <= 2 && c.height == 2);
    CHECK(copy->at(map, 1.05f, -2.25f).way[1] < -500);
    CHECK(std::abs(copy->at(map, 1.45f, -2.05f).way[0] - 1024 * (1 - 0.4f / 0.45f)) <= 2);   // the outermost cell still feels it
    CHECK_EQ(copy->at(map, 1.55f, -2.05f).way[0], 0);
    map.step(p);                                          // it lasts: one more, and none has faded
    CHECK(std::abs(copy->at(map, 1.25f, -2.05f).way[0] - 2 * kHere) <= 4);
    // It fades, and the square goes on in the meantime.
    p.count = 0;
    p.fades = 0.5f;
    p.corner[0] = -11;
    map.step(p);
    CHECK(std::abs(copy->at(map, 1.25f, -2.05f).way[0] - kHere) <= 4);
    for (int i = 0; i < 12; ++i) map.step(p);
    CHECK(!map.any());
    CHECK_EQ(copy->at(map, 1.25f, -2.05f).way[0], 0);
    // What the square leaves behind does not come in again on its other side.
    p = one_push(-9.95f, 0.05f);
    p.corner[0] = -11;
    map.step(p);
    CHECK(copy->at(map, -9.75f, 0.05f).way[0] > 500);
    p.count = 0;
    p.corner[0] = -8;
    map.step(p);
    CHECK_EQ(copy->at(map, -9.75f, 0.05f).way[0], 0);
    // Two frames in one step leave the same as each in its own.
    own::PushMap single, both;
    own::PlantPushes q = one_push(1.05f, -2.05f);
    q.share = 0.15f;
    q.lasts(1);
    CHECK(std::abs(q.fades - 0.15f) < 1e-6f && std::abs(q.adds - 1) < 1e-6f);
    for (int i = 0; i < 3; ++i) single.step(q);
    both.step(q);
    q.lasts(2);
    both.step(q);
    const auto a = std::make_unique<Copy>(), b = std::make_unique<Copy>();
    const int way = a->at(single, 1.25f, -2.05f).way[0];
    CHECK(way > 100 && std::abs(way - b->at(both, 1.25f, -2.05f).way[0]) <= 1);
    // A place outside of it, and one that is nowhere near.
    own::PushMap other;
    other.step(one_push(100, 0));
    CHECK(!other.any());
    other.step(one_push(1e30f, 0));
    CHECK(!other.any());
    other.step(one_push(0, 0));
    p.corner[0] = p.corner[1] = 500;                      // a cut to another place
    other.step(p);
    CHECK(!other.any());
}

NXTEST(push_list) {
    alignas(16) uint8_t map[192] = {};
    const auto put = [&](size_t at, auto v) { std::memcpy(map + at, &v, sizeof v); };
    std::array<std::array<float, 8>, 20> people = {};
    for (size_t i = 0; i < people.size(); ++i) people[i] = {static_cast<float>(20 - i) * 0.5f, 3, 12.8f, 0, 0.4f};
    people[2][0] = 40;                                    // out of the square
    const auto list = [&](size_t count) {
        put(16, reinterpret_cast<uint64_t>(people.data()));
        put(24, reinterpret_cast<uint64_t>(people.data()) + 32 * count);
    };
    put(0, 25.6f);
    put(4, 256);
    put(8, uint8_t{1});
    put(168, 0.3f);
    put(172, 1.0f / 30);
    put(176, 0.5f);
    put(180, 0.4f);
    list(3);
    own::PlantPushes p;
    const auto read = [&] {
        reading::Reader r;
        return reading::pushes::read(r, reinterpret_cast<uint64_t>(map), p);
    };
    REQUIRE(read());
    CHECK_EQ(p.count, 2u);
    CHECK(p.points[0][0] == 10.0f && p.points[0][1] == 3 && p.points[0][3] == 0.4f && p.points[1][0] == 9.5f);   // in the list's order
    CHECK(std::abs(p.fades - 0.3f) < 1e-5f && std::abs(p.adds - 1) < 1e-5f && p.grass == 0.5f && p.leaves == 0.4f);
    list(20);
    REQUIRE(read());
    CHECK_EQ(p.count, 16u);
    CHECK(p.points[0][0] == 10.0f && p.points[2][0] == 8.5f && p.points[15][0] == 2.0f);
    // The game has sorted them by their way from a place, here 0, and the square lies around that but for a rounding, here from -12. The
    // sixteenth is the one 4 away, not the next one, though that is nearer to the square's middle.
    const auto usual = people;
    for (size_t i = 0; i < 15; ++i) people[i][0] = 0.1f * static_cast<float>(i);
    people[15][0] = -4;
    people[16][0] = 5;
    put(96, -12.0f);
    list(17);
    REQUIRE(read());
    CHECK_EQ(p.count, 16u);
    CHECK_EQ(p.points[15][0], -4.0f);
    // Who stands beside the square counts as long as one cell of theirs lies in it: 0.4 is four cells to each side.
    const auto alone = [&](float x) {
        people[0][0] = x;
        list(1);
        return read() ? p.count : 99u;
    };
    CHECK(alone(-12.35f) == 1 && alone(-12.6f) == 0 && alone(13.95f) == 1 && alone(14.05f) == 1 && alone(14.15f) == 0);   // 14.05: from the cell after the last
    CHECK(alone(std::numeric_limits<float>::quiet_NaN()) == 0 && alone(std::numeric_limits<float>::infinity()) == 0 && alone(1e30f) == 0);
    for (const float side : {0.0f, -1.0f, std::numeric_limits<float>::quiet_NaN()}) {
        put(0, side);
        CHECK(!read());
    }
    put(0, 25.6f);
    put(4, 0);
    CHECK(!read());
    put(4, 256);
    put(96, 0.0f);
    people = usual;
    list(20);
    put(172, 5.0f);                                       // a long stop
    REQUIRE(read());
    CHECK(p.fades <= 1 && p.adds <= 3.01f);
    // Two frames at 60 in a second do the same as one at 30, and a frame without time does nothing.
    put(172, 1.0f / 60);
    REQUIRE(read());
    CHECK(std::abs((1 - p.fades) * (1 - p.fades) - 0.7f) < 1e-5f && std::abs(p.adds * (1 - p.fades) + p.adds - 1) < 1e-5f);
    put(172, 0.0f);
    REQUIRE(read());
    CHECK(p.fades == 0 && p.adds == 0);
    put(168, 0.0f);
    put(172, 1.0f / 30);
    REQUIRE(read());
    CHECK(p.fades == 0 && std::abs(p.adds - 1) < 1e-5f);
    put(168, 0.3f);
    put(24, reinterpret_cast<uint64_t>(people.data()) + 33);
    CHECK(!read());
    list(0);
    put(96, std::numeric_limits<float>::quiet_NaN());
    CHECK(!read());
    put(96, 0.0f);
    put(8, uint8_t{0});                                   // switched off
    CHECK(!read());
}

// The game empties its list before the graph starts. All scenes of a graph get what was in it, and the next graph gets nothing of it.
NXTEST(push_order) {
    alignas(16) uint8_t map[192] = {}, other[192] = {};
    const std::array<float, 8> person = {5, 3, 6, 0, 0.4f};
    const auto put = [&](uint8_t* to, size_t at, auto v) { std::memcpy(to + at, &v, sizeof v); };
    const auto list = [&](uint8_t* to, size_t count) {
        put(to, 0, 25.6f);
        put(to, 4, 256);
        put(to, 8, uint8_t{1});
        put(to, 16, reinterpret_cast<uint64_t>(person.data()));
        put(to, 24, reinterpret_cast<uint64_t>(person.data()) + 32 * count);
        put(to, 168, 0.3f);
        put(to, 172, 1.0f / 60);
    };
    const auto addr = [](const uint8_t* p) { return reinterpret_cast<uint64_t>(p); };
    using namespace reading::pushes;
    list(map, 1);
    list(other, 0);
    keep_list(addr(map));
    list(map, 0);
    own::PlantPushes given;
    CHECK(begin_graph(addr(map), given));
    const own::PlantPushes a = given;
    CHECK(a.count == 1 && a.points[0][0] == 5 && a.place == addr(map) && a.number != 0);
    CHECK(begin_graph(addr(map), given));
    CHECK(given.count == 0 && given.number != a.number && given.adds > 0);
    CHECK(std::abs(given.clock - a.clock - 0.5) < 1e-4);  // in pictures of a 30th of a second
    list(map, 1);                                         // two places in memory: only the one that is drawn counts
    keep_list(addr(map));
    list(map, 0);
    CHECK(begin_graph(addr(other), given));
    CHECK(given.count == 0 && given.place == addr(other));
    // No graph came for the list: it is good for the next frame, and not for the one after it, when another place can lie there.
    for (const int frames : {1, 2}) {
        list(map, 1);
        keep_list(addr(map));
        list(map, 0);
        for (int i = 0; i < frames; ++i) own::frame_asked();
        if (frames == 2) keep_list(addr(other));          // nor does a later list of another place keep it
        CHECK(begin_graph(addr(map), given));
        CHECK_EQ(given.count, frames == 1 ? 1u : 0u);
    }
    // The game begins with an empty ground: each graph from there on has another number for that, also when the first one is not drawn.
    const uint32_t emptied = given.emptied;
    keep_list(addr(map), reading::faults(), true);
    CHECK(begin_graph(addr(map), given) && given.emptied != emptied);
    const uint32_t once = given.emptied;
    keep_list(addr(map));
    CHECK(begin_graph(addr(map), given) && given.emptied == once);
    keep_list(0);
    CHECK(!begin_graph(0, given));
    CHECK(given.count == 0 && given.place == 0);
}

// The task of the list says that the game begins with an empty ground. Its graph and all after it have another number then.
NXTEST(pushes_that_begin_anew) {
    using namespace reading::pushes;
    config_set("gfx", "own_renderer", "true");
    own::configure();
    REQUIRE(own::wanted());
    alignas(16) static uint8_t task[2048] = {};
    auto c = std::make_unique<::Ctx>();
    c->x[20] = reinterpret_cast<uint64_t>(task);
    const auto usual = std::exchange(reading::snapshot_span, [](uint64_t at, uint64_t bytes) { return (at < mem::kAliasBase || at >= mem::kKernelBase) && mem::recording_readable(at, bytes); });
    const auto number = [&](uint8_t anew) {
        task[0x4c4] = anew;
        own::PlantPushes mine;
        list_ready(c.get(), 0, nullptr);
        graph_start(mine);
        return mine.emptied;
    };
    const uint32_t first = number(0);
    CHECK_EQ(number(0), first);
    CHECK_EQ(number(1), first + 1);
    CHECK_EQ(number(0), first + 1);
    CHECK_EQ(number(1), first + 2);
    reading::snapshot_span = usual;
    config_set("gfx", "own_renderer", "false");
    own::configure();
}

// The game gives memory back while the list is read, or while the place is looked for: the graph's start says so, once.
NXTEST(pushes_that_are_cut_short) {
    using namespace reading::pushes;
    own::PlantPushes mine;
    config_set("gfx", "own_renderer", "true");
    own::configure();
    REQUIRE(own::wanted());
    alignas(16) static uint8_t task[2048] = {};            // not on the stack: Windows puts that where the game's memory could be, now and then
    auto c = std::make_unique<::Ctx>();
    c->x[20] = reinterpret_cast<uint64_t>(task);
    static uint64_t gone;                                 // where the game's memory could be, and is not
    MEMORY_BASIC_INFORMATION info = {};
    for (gone = mem::kAliasBase; VirtualQuery(reinterpret_cast<const void*>(gone), &info, sizeof info) && info.State != MEM_FREE;) gone = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
    REQUIRE(info.State == MEM_FREE && gone < mem::kKernelBase);
    const auto outside = [](uint64_t at, uint64_t bytes) { return (at < mem::kAliasBase || at >= mem::kKernelBase) && mem::recording_readable(at, bytes); };
    const auto with_gone = [](uint64_t at, uint64_t bytes) { return at - gone < 4096 || ((at < mem::kAliasBase || at >= mem::kKernelBase) && mem::recording_readable(at, bytes)); };
    const auto usual = std::exchange(reading::snapshot_span, with_gone);
    list_ready(c.get(), 0, nullptr);
    CHECK(graph_start(mine));                             // there is no list, and nothing was cut short
    std::memcpy(task + 32, &gone, 8);
    list_ready(c.get(), 0, nullptr);
    CHECK(!graph_start(mine));
    CHECK(graph_start(mine));                             // the next one has nothing to do with it
    list_ready(c.get(), 0, nullptr);
    for (int i = 0; i < 2; ++i) own::frame_asked();
    CHECK(graph_start(mine));                             // nor has one that comes much later
    reading::snapshot_span = [](uint64_t at, uint64_t) { return at >= 0x10000; };
    CHECK(!graph_start(mine));
    reading::snapshot_span = outside;
    CHECK(graph_start(mine));
    reading::snapshot_span = usual;
    config_set("gfx", "own_renderer", "false");
    own::configure();
}

namespace {
// A thread that does one thing after the other, each while the test waits.
struct Elsewhere {
    std::mutex mutex;
    std::condition_variable changed;
    std::function<void()> job;
    bool over = false;
    std::thread thread{[this] {
        std::unique_lock<std::mutex> lk(mutex);
        for (;;) {
            changed.wait(lk, [&] { return over || job; });
            if (!job) return;
            job();
            job = nullptr;
            changed.notify_all();
        }
    }};
    void operator()(std::function<void()> f) {
        std::unique_lock<std::mutex> lk(mutex);
        job = std::move(f);
        changed.notify_all();
        changed.wait(lk, [&] { return !job; });
    }
    ~Elsewhere() {
        { const std::lock_guard<std::mutex> lk(mutex); over = true; }
        changed.notify_all();
        thread.join();
    }
};
}  // namespace

// Two threads read their lists, and only then their graphs start: each has its own people, and what was cut short on one costs the other nothing.
NXTEST(pushes_of_two_threads) {
    using namespace reading::pushes;
    config_set("gfx", "own_renderer", "true");
    own::configure();
    constexpr uint64_t kPlace = reading::kMain + 0x216a678;
    uint8_t* const page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(kPlace & ~0xffffull), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    REQUIRE(page);
    static uint64_t gone;                                 // where the game's memory could be, and is not
    MEMORY_BASIC_INFORMATION info = {};
    for (gone = mem::kAliasBase; VirtualQuery(reinterpret_cast<const void*>(gone), &info, sizeof info) && info.State != MEM_FREE;) gone = reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
    REQUIRE(info.State == MEM_FREE && gone < mem::kKernelBase);
    const auto usual = std::exchange(reading::snapshot_span, [](uint64_t at, uint64_t) { return at >= 0x10000; });
    const auto addr = [](const void* p) { return reinterpret_cast<uint64_t>(p); };
    const auto put = [](void* to, size_t at, auto v) { std::memcpy(static_cast<uint8_t*>(to) + at, &v, sizeof v); };
    // From the game's own pointer to the place that is drawn.
    struct alignas(16) Bytes { uint8_t b[2048] = {}; };   // the task is read as far as 0x4c4
    const auto world = std::make_unique<std::array<Bytes, 7>>();
    auto& [holder, places, last, scene, maps, other_maps, tasks] = *world;
    put(page, kPlace & 0xffff, addr(&holder));
    put(&holder, 0, addr(&places));
    put(&places, 32, addr(&last) + 8);
    put(&last, 0, addr(&scene));
    const auto drawn = std::make_unique<Bytes>();
    put(&scene, 40, addr(drawn.get()));
    std::array<std::array<float, 8>, 2> people = {{{5, 3, 6, 0, 0.4f}, {7, 3, 6, 0, 0.4f}}};
    const auto list = [&](Bytes& map, int who) {          // who: -1, nobody
        put(&map, 0, 25.6f);
        put(&map, 4, 256);
        put(&map, 8, uint8_t{1});
        put(&map, 16, addr(&people[std::max(who, 0)]));
        put(&map, 24, addr(&people[std::max(who, 0)]) + (who < 0 ? 0 : 32));
        put(&map, 168, 0.3f);
        put(&map, 172, 1.0f / 60);
    };
    Elsewhere a, b;
    const auto ready = [&](uint64_t map) {
        put(&tasks, 32, map);
        ::Ctx c = {};
        c.x[20] = addr(&tasks);
        list_ready(&c, 0, nullptr);
    };
    struct Got { bool whole; own::PlantPushes pushes; };
    const auto start = [&](Elsewhere& on, const Bytes& map) {
        put(drawn.get(), 480, addr(&map));
        Got g;
        on([&] { g.whole = graph_start(g.pushes); });
        return g;
    };
    for (Bytes* const second : {&maps, &other_maps}) {    // the same place, and another one
        list(maps, 0);
        a([&] { ready(addr(&maps)); });
        list(maps, -1);
        list(*second, 1);
        b([&] { ready(addr(second)); });
        list(*second, -1);
        list(maps, -1);
        const Got of_a = start(a, maps), of_b = start(b, *second);
        CHECK(of_a.whole && of_a.pushes.count == 1 && of_a.pushes.points[0][0] == 5);
        CHECK(of_b.whole && of_b.pushes.count == 1 && of_b.pushes.points[0][0] == 7);
        CHECK(of_a.pushes.number != of_b.pushes.number && of_b.pushes.clock > of_a.pushes.clock);   // these all graphs share
        const Got next = start(a, maps);
        CHECK(next.whole && next.pushes.count == 0);
        // The second one's read is cut short.
        list(maps, 0);
        a([&] { ready(addr(&maps)); });
        list(maps, -1);
        b([&] { ready(gone); });
        const Got fine = start(a, maps), lost = start(b, *second);
        CHECK(fine.whole && fine.pushes.count == 1 && fine.pushes.points[0][0] == 5);
        CHECK(!lost.whole && lost.pushes.count == 0);
        CHECK(start(b, *second).whole);
    }
    // Two places have their lists ready on one thread before a graph starts: each keeps its own, and a graph gets that of the place it draws. What is left is gone then.
    for (Bytes* const drawn_place : {&maps, &other_maps}) {
        const auto both = [&] {
            list(maps, 0);
            list(other_maps, 1);
            a([&] { ready(addr(&maps)); });
            a([&] { ready(addr(&other_maps)); });
        };
        both();
        list(maps, -1);
        list(other_maps, -1);
        const Got g = start(a, *drawn_place);
        CHECK(g.whole && g.pushes.count == 1 && g.pushes.points[0][0] == (drawn_place == &maps ? 5 : 7));
        CHECK_EQ(start(a, maps).pushes.count, 0u);
        CHECK_EQ(start(a, other_maps).pushes.count, 0u);
        both();                                           // and a third one's was cut short: that costs these nothing
        a([&] { ready(gone); });
        const Got fine = start(a, *drawn_place);
        CHECK(fine.whole && fine.pushes.count == 1);
        both();                                           // the list is read again: the newer one counts
        list(*drawn_place, -1);
        a([&] { ready(addr(drawn_place)); });
        CHECK_EQ(start(a, *drawn_place).pushes.count, 0u);
    }
    // More places than there is room for: the first one's is forgotten.
    static std::array<Bytes, 5> many;                     // not on the stack, as above
    for (Bytes& m : many) {
        list(m, 0);
        a([&] { ready(addr(&m)); });
    }
    CHECK_EQ(start(a, many[4]).pushes.count, 1u);
    for (Bytes& m : many) a([&] { ready(addr(&m)); });
    const Got first = start(a, many[0]);
    CHECK(first.whole && first.pushes.count == 0);
    reading::snapshot_span = usual;
    VirtualFree(page, 0, MEM_RELEASE);
    config_set("gfx", "own_renderer", "false");
    own::configure();
}
