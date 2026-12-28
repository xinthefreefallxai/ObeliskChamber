// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_step_log (ObeliskChamber_own_steps.h): what is read of a made-up plan, and which lines come when plans change.
#include <Windows.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "ObeliskChamber_own_steps.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_steps)

using namespace nxrt::games::ObeliskChamber;
using own_read::kMain;
using own_steps::Marks;
using own_steps::Picture;
using own_steps::Scene;
using own_steps::Step;

namespace {
constexpr uint32_t kLight = 0xbc92e0, kSky = 0xbb06a0, kGlow = 0xbbe2b0, kCurve = 0xbd4980, kShapes = 0xb9f550, kUnknown = 0xb12340;
uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }
template<class T> void put(uint8_t* at, uint64_t offset, T v) { std::memcpy(at + offset, &v, sizeof v); }
uint64_t g_cut = 0;                          // an address that cannot be read

// Where the game's code and the kind of view would be.
bool main_there() {
    static const bool ok = VirtualAlloc(reinterpret_cast<void*>(kMain + 0xb00000), 0xf0000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) &&
                           VirtualAlloc(reinterpret_cast<void*>(kMain + 0x2210000), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    return ok;
}

struct Game {
    struct alignas(8) Block { uint8_t bytes[256] = {}; };
    std::deque<Block> blocks;
    std::deque<std::array<uint64_t, 4>> types;
    std::vector<uint64_t> list;
    alignas(8) uint8_t graph[96] = {}, argument[136] = {};
    uint8_t* block() { return blocks.emplace_back().bytes; }
    // group: of a shapes pass, in what its closure holds
    uint8_t* step(uint32_t pass, bool on = true, int32_t group = 0) {
        uint8_t *n = block(), *closure = block();
        put(n, 0, addr(&types.emplace_back(std::array<uint64_t, 4>{0, 0, 0, kMain + pass})));
        n[84] = on;
        put(n, 0xd8, addr(closure));
        put(closure, 8, group);
        list.push_back(addr(n));
        return n;
    }
    bool read(Picture& p, bool scene = true) {
        put(graph, 48, addr(list.data()));
        put(graph, 56, addr(list.data() + list.size()));
        put(graph, 72, uint64_t{0x100000});
        put(graph, 80, uint64_t{0x100000 + 16 * 131});
        put(reinterpret_cast<uint8_t*>(kMain) + kShapes, own_graph::kLoadsClosure, uint32_t{0xf9400000u | 0xd8 / 8 << 10});
        own_read::snapshot_span = [](own_read::Addr at, uint64_t bytes) { return at >= 0x10000 && (!g_cut || g_cut < at || g_cut >= at + bytes); };
        const bool ok = own_steps::read(addr(graph), scene ? addr(argument) : 0, p);
        own_read::snapshot_span = nullptr;
        return ok;
    }
};

// A log and what it said.
struct Said {
    own_steps::Log log;
    std::vector<std::string> lines;
    Picture p;
    void add(std::vector<Step> steps, Marks marks = {Scene::Drawn, true, true, true, false, false, true, true}, uint64_t place = 0x1000, int times = 1) {
        std::copy(steps.begin(), steps.end(), p.steps.begin());
        p.count = steps.size();
        p.marks = marks;
        p.place = place;
        p.resources = 100;
        for (int i = 0; i < times; ++i) log.add(p, [&](const std::string& s) { lines.push_back(s); });
    }
    std::vector<std::string> take() { return std::exchange(lines, {}); }
};
bool has(const std::string& line, const char* what) { return line.find(what) != std::string::npos; }
size_t with(const std::vector<std::string>& lines, const char* what) {
    return static_cast<size_t>(std::count_if(lines.begin(), lines.end(), [&](const std::string& l) { return has(l, what); }));
}
}  // namespace

NXTEST(a_plan_is_read) {
    REQUIRE(main_there());
    Game g;
    g.step(kLight);
    g.step(kSky, false);
    g.step(kShapes, true, 1);
    g.step(kShapes, true, 2);
    g.step(kUnknown);
    const uint8_t flags[11] = {0, 1, 1, 1, 0, 1, 0, 1, 0, 0, 1};   // upscaler (0: on), depth, people's depth, earlier, first, people first, water, sun, people's sun, held, count
    std::memcpy(g.argument + 116, flags, sizeof flags);
    put(g.argument, 0, uint64_t{0x123450});
    put(g.argument, 112, int32_t{2});
    put(reinterpret_cast<uint8_t*>(kMain), 0x2219380, uint32_t{7});
    Picture p;
    REQUIRE(g.read(p));
    CHECK(p.same_steps({{kLight}, {kShapes, 1}, {kShapes, 2}, {kUnknown}}));
    CHECK(!p.same_steps({{kLight}, {kShapes, 2}, {kShapes, 1}, {kUnknown}}));
    CHECK_EQ(p.resources, 131u);
    CHECK_EQ(p.place, 0x123450ull);
    CHECK((p.marks == Marks{Scene::Drawn, true, true, true, false, true, true, false, 7, 2}));
    g.argument[116] = 1;
    g.argument[120] = 1;
    g.argument[125] = 1;
    REQUIRE(g.read(p));
    CHECK((p.marks == Marks{Scene::Held, false, true, true, true, true, true, false, 7, 2}));
    REQUIRE(g.read(p, false));
    CHECK(p.marks == Marks{});
    CHECK_EQ(p.place, 0ull);
    CHECK_EQ(p.count, 4u);
    for (const uint64_t cut : {g.list[4], addr(&g.types[2]) + 24, addr(g.argument) + 116, addr(g.list.data()), kMain + 0x2219380}) {
        g_cut = cut;
        CHECK(!g.read(p));
        g_cut = 0;
    }
    CHECK(own_steps::name({kShapes, 2}) == "TaskPrimitive 2");
    CHECK(own_steps::name({kUnknown}) == "main+0xb12340");
    CHECK(own_steps::name({0xba8360, 0xba8b80}) == "TaskEffect ba8b80");
}

NXTEST(only_changes_are_told) {
    Said s;
    const std::vector<Step> plain = {{kLight}, {kSky}, {kCurve}}, glow = {{kLight}, {kSky}, {kGlow}, {kCurve}}, turned = {{kSky}, {kLight}, {kCurve}};
    s.add(plain);
    auto l = s.take();
    REQUIRE(l.size() == 2u);
    CHECK(has(l[0], "picture 1: plan 1 (new), 3 steps, 100 images and buffers, scene, settings 1, kind 0"));
    CHECK(!has(l[0], "no ") && !has(l[0], "first picture"));
    CHECK(has(l[1], "plan 1: TaskDeferredLit, TaskSkyComp, Task3DFinal"));
    s.add(plain, s.p.marks, 0x1000, 50);
    CHECK(s.take().empty());
    s.add(glow);
    l = s.take();
    REQUIRE(l.size() == 3u);
    CHECK(has(l[0], "picture 52: plan 2 (new)"));
    CHECK(has(l[1], "plan 2 against plan 1, more: TaskDiffusion"));
    s.add(plain);
    l = s.take();
    REQUIRE(l.size() == 1u);
    CHECK(has(l[0], "picture 53: plan 1, 3 steps"));
    s.add(turned);
    l = s.take();
    REQUIRE(l.size() == 3u);
    CHECK(has(l[1], "plan 3 against plan 1: the same steps in another order"));
    s.add(plain);
    s.take();
    Marks m = s.p.marks;
    m.first = true;
    s.add(plain, m);
    l = s.take();
    REQUIRE(l.size() == 1u);
    CHECK(has(l[0], "first picture"));
    s.add(plain, m, 0x2000);
    l = s.take();
    REQUIRE(l.size() == 1u);
    CHECK(has(l[0], "settings 2"));
    s.add({{kCurve}}, {}, 0);
    l = s.take();
    REQUIRE(l.size() == 3u);
    CHECK(has(l[0], "no scene") && !has(l[0], "settings"));
    CHECK(has(l[1], "less: TaskDeferredLit, TaskSkyComp"));
    s.log.unreadable([&](const std::string& t) { s.lines.push_back(t); });
    s.log.unreadable([&](const std::string& t) { s.lines.push_back(t); });
    CHECK_EQ(s.take().size(), 1u);
}

NXTEST(the_sums) {
    Said s;
    const Marks held = {Scene::Held, true, true, true};
    s.add({{kLight}, {kShapes, 1}, {kShapes, 1}, {kCurve}}, s.p.marks, 0, 10);   // without a scene: not counted among those with one
    s.add({{kLight}, {kSky}, {kShapes, 1}, {kShapes, 1}, {kCurve}}, {Scene::Drawn, true, true, true}, 1, 7);
    s.add({{kLight}, {kGlow}, {kCurve}}, {Scene::Drawn, true, true, true}, 1, 3);
    s.add({{kCurve}}, held, 1, 2);
    s.take();
    s.log.sum([&](const std::string& t) { s.lines.push_back(t); });
    const auto l = s.take();
    REQUIRE(l.size() == 3u);
    CHECK(has(l[0], "22 pictures so far"));
    CHECK(has(l[1], "1: 10, 2: 7, 3: 3, 4: 2"));
    CHECK(has(l[2], "of 10 pictures with a scene"));
    CHECK(has(l[2], "TaskDiffusion: 3, ") && has(l[2], "TaskSkyComp: 7") && has(l[2], "TaskPrimitive 1: 7"));
    CHECK(!has(l[2], "TaskDeferredLit") && !has(l[2], "Task3DFinal"));
    s.add({{kCurve}}, held, 1, static_cast<int>(own_steps::Log::kSumEvery) - 22);
    CHECK_EQ(with(s.take(), "pictures so far"), 1u);
}

// How long a scene is softened behind a menu before its picture is held, and that somebody notices when it never is.
NXTEST(a_menu_holds_the_picture) {
    Said s;
    const std::vector<Step> soft = {{kLight}, {0xbc08a0}, {kCurve}}, held = {{0xbc08a0}, {kCurve}}, plain = {{kLight}, {kCurve}};
    const Marks scene = {Scene::Drawn, true, true, true}, kept = {Scene::Held, true, true, true};
    s.add(plain, scene, 1, 5);
    s.add(soft, scene, 1, 90);
    CHECK_EQ(with(s.take(), "softened"), 0u);
    s.add(held, kept, 1, 400);
    auto l = s.take();
    CHECK_EQ(with(l, "softened for 90 pictures, then its picture was held"), 1u);
    CHECK_EQ(with(l, "softened"), 1u);
    s.add(soft, scene, 1, 12);                              // it closes
    s.add(plain, scene, 1);
    CHECK_EQ(with(s.take(), "softened for 12 pictures, then no more"), 1u);
    s.add(soft, scene, 1, 299);
    CHECK_EQ(with(s.take(), "softened"), 0u);
    s.add(soft, scene, 1, 100);
    CHECK_EQ(with(s.take(), "for 300 pictures and is still drawn"), 1u);
    s.log.sum([&](const std::string& t) { s.lines.push_back(t); });
    CHECK_EQ(with(s.take(), "3 times the whole scene was softened, as behind a menu: 1 times it was held then, 501 pictures of a scene were drawn meanwhile, at most 399"), 1u);
}

// A plan that goes to and fro does not fill the log, and more plans than are kept are counted together.
NXTEST(the_log_stays_small) {
    Said s;
    for (int i = 0; i < 599; ++i) s.add(i % 2 ? std::vector<Step>{{kLight}, {kCurve}} : std::vector<Step>{{kLight}, {kSky}, {kCurve}});
    auto l = s.take();
    CHECK_EQ(with(l, "(new)"), 2u);
    CHECK_EQ(with(l, "steps: picture "), size_t{2 + own_steps::Log::kMostChanges});
    s.add({{kLight}, {kCurve}});
    l = s.take();
    REQUIRE(l.size() == 2u);
    CHECK(has(l[0], "steps: 567 more changes in 600 pictures"));
    CHECK(has(l[1], "picture 600: plan 2"));     // it tells again
    std::vector<Step> many;
    for (uint32_t i = 0; i < own_graph::kMostPasses; ++i) many.push_back({kUnknown + i * 4});
    for (uint32_t i = 0; i < 300; ++i) {
        many[i % many.size()].pass += 0x10000;
        s.add(many);
    }
    l = s.take();
    CHECK_EQ(with(l, "(new)"), own_steps::Log::kMostPlans - 2);
    CHECK(with(l, "plan ?") > 0 && with(l, "plan ?") <= own_steps::Log::kMostChanges);
    CHECK(std::all_of(l.begin(), l.end(), [](const std::string& t) { return t.size() < own_steps::Log::kLine + 100; }));
    CHECK(with(l, "steps: plan 3: main+0x") > 1);
    s.log.sum([&](const std::string& t) { s.lines.push_back(t); });
    CHECK(has(s.take()[0], "102 of plans past the first 200"));
}
