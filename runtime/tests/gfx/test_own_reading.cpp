// SPDX-License-Identifier: GPL-3.0-or-later
// The thread that reads the game's scene (nxrt/own_reading.h): order, waiting, what happens to the marks of a scene that is read twice, and the comparison of two
// readings, which has to see a change of every single thing.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "nvn_app.h"
#include "nvn_impl.h"
#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/own_reading.h"
#include "own/own_textures.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_reading)

using namespace nxrt;

namespace {
std::shared_ptr<own::Scene> world(size_t draws, uint64_t view = 0, bool cut = false) {
    auto s = std::make_shared<own::Scene>();
    s->draws.resize(draws);
    s->view_id = view;
    s->cut = cut;
    return s;
}
// Holds a reading until somebody waits for it: the log says so, and that opens the gate. So no test depends on who is faster.
struct Gate {
    static inline std::atomic<Gate*> now{nullptr};
    std::atomic<bool> open{false}, reached{false};
    std::atomic<int> said{0};                // lines about a wait, with what the thread is at
    const char* at;
    int opens_after;
    std::chrono::milliseconds usual = std::exchange(own::reading_hangs_after, std::chrono::milliseconds(1));
    explicit Gate(const char* where = "its start", int lines = 1) : at(where), opens_after(lines) {
        now = this;
        log_set_sink([](LogLevel, const char* line, void*) { if (Gate* g = now) g->hear(line); }, nullptr);
    }
    ~Gate() {
        release();                           // where a mistake let everybody go on
        own::finish_readings(false);
        now = nullptr;
        log_set_sink(nullptr, nullptr);
        own::reading_hangs_after = usual;
    }
    void hear(const std::string& line) {
        if (line.find(std::string("for the reading thread, which is at ") + at) == std::string::npos) return;
        if (++said >= opens_after && reached) release();
    }
    void release() {
        open = true;
        open.notify_all();
    }
    void pass() {
        reached = true;
        reached.notify_all();
        open.wait(false);
    }
};
}  // namespace

// First in this file: with the thread's line made there is nothing to see.
NXTEST(who_only_waits_makes_nothing) {
    static int made;
    made = 0;
    own::reading_start_for_test = [](const char*) { ++made; };
    own::finish_readings(false);
    own::finish_readings(true);
    own::stop_readings();
    CHECK_EQ(made, 0);
    own::reading_start_for_test = [](const char* step) { if (std::string(step) == "line") throw std::bad_alloc(); };
    (void)own::start_reading([](own::Reading&) {});   // no memory for it, if it is the first: the next one makes it
    own::finish_readings(true);
    own::reading_start_for_test = nullptr;
    const auto r = own::start_reading([](own::Reading&) { own::publish(world(2)); });
    REQUIRE(r);
    own::finish_readings(true);
    CHECK(r->scene.world != nullptr);
}

NXTEST(one_after_the_other) {
    own::finish_readings(false);             // nothing was started
    CHECK(!own::world_waiting());
    std::vector<std::shared_ptr<own::Reading>> all;
    std::vector<int> order;                  // by the one thread, one after the other
    std::vector<std::thread::id> who;
    Gate gate;
    for (int i = 0; i < 5; ++i)
        all.push_back(own::start_reading([&, i](own::Reading&) {
            if (!i) gate.pass();
            order.push_back(i);
            who.push_back(std::this_thread::get_id());
            if (i != 3) own::publish(world(static_cast<size_t>(i) + 1));
        }));
    CHECK(!all[0]->over && !all[4]->over);
    own::finish_readings(false);
    CHECK(gate.open);
    CHECK((order == std::vector<int>{0, 1, 2, 3, 4}));
    for (size_t i = 0; i < all.size(); ++i) {
        CHECK(all[i]->over);
        CHECK(who[i] == who[0] && who[i] != std::this_thread::get_id());
        all[i]->wait();
        const auto& w = all[i]->scene.world;
        CHECK(i == 3 ? !w : w && w->draws.size() == i + 1);
    }
    CHECK(!own::world_waiting());            // nothing went into the scene that all threads share
}

// What the render thread gives to the thread that reads is done once, by one of the two, and finish returns after that.
NXTEST(beside_the_render_thread) {
    own::stop_readings();
    std::atomic<int> done{0};
    std::thread::id who;
    const auto work = [&] { who = std::this_thread::get_id(); ++done; };
    {
        own::Beside none;
        CHECK(!none.give(work));             // that thread is not there, and none is made for this
        CHECK(!none.finish());
        CHECK_EQ(done.load(), 0);
    }
    const auto start = [] {
        const auto r = own::start_reading([](own::Reading&) {});
        r->wait();
    };
    // Right after a reading the thread may still be at its end.
    const auto give = [](own::Beside& b, std::function<void()> f) {
        for (int i = 0; i < 5000; ++i) {
            if (b.give(f)) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return false;
    };
    start();
    int by_it = 0;
    for (int i = 0; i < 2000; ++i) {         // at once, or a little later: whoever comes first
        own::Beside b;
        REQUIRE(give(b, work));
        CHECK(!b.give(work));                // one at a time
        if (i % 2) for (int n = 0; n < 200 * (i % 50); ++n) std::atomic_signal_fence(std::memory_order_seq_cst);
        if (i == 7) while (!done || done.load() < 8) std::this_thread::yield();   // surely by the other
        const bool other = b.finish();
        CHECK_EQ(done.load(), i + 1);
        CHECK(other == (who != std::this_thread::get_id()));
        CHECK(i != 7 || other);
        by_it += other;
        CHECK(!b.finish());                  // nothing is left
    }
    std::printf("      %d of 2000 by the thread that reads\n", by_it);
    // The same one again, and what is thrown reaches the one who finishes.
    own::Beside b;
    for (const bool later : {false, true}) {
        std::atomic<bool> begun{false};
        REQUIRE(give(b, [&] { begun = true; throw std::bad_alloc(); }));
        while (later && !begun) std::this_thread::yield();
        bool thrown = false;
        try { b.finish(); } catch (const std::bad_alloc&) { thrown = true; }
        CHECK(thrown && begun);
    }
    REQUIRE(give(b, work));
    b.finish();
    CHECK_EQ(done.load(), 2001);
    // Nobody finishes it: what has begun is over before it goes, the rest is never done.
    for (int i = 0; i < 200; ++i) {
        std::atomic<int> begun{0}, over{0};
        {
            own::Beside left;
            REQUIRE(give(left, [&] { ++begun; std::this_thread::yield(); ++over; }));
            while (i % 2 && !begun) std::this_thread::yield();
        }
        CHECK(begun == over && (i % 2 == 0 || over == 1));
    }
    {   // it has a scene to read
        Gate gate;
        const auto slow = own::start_reading([&](own::Reading&) { gate.pass(); });
        CHECK(!b.give(work));
        slow->wait();
    }
    {   // a scene comes while it is at something for the render thread: it is read after that
        std::atomic<bool> begun{false}, go{false};
        std::vector<int> order;
        REQUIRE(give(b, [&] { begun = true; go.wait(false); order.push_back(1); }));
        while (!begun) std::this_thread::yield();
        const auto r = own::start_reading([&](own::Reading&) { order.push_back(2); });
        CHECK(!r->over);
        go = true;
        go.notify_all();
        own::finish_readings(true);
        CHECK(b.finish());
        CHECK((order == std::vector<int>{1, 2}));
    }
    {   // the end of the game waits for what has begun
        std::atomic<bool> begun{false}, over{false};
        REQUIRE(give(b, [&] { begun = true; std::this_thread::sleep_for(std::chrono::milliseconds(20)); over = true; }));
        while (!begun) std::this_thread::yield();
        own::stop_readings();
        CHECK(over && b.finish());
        CHECK(!b.give(work));
    }
}

NXTEST(waits_for_one) {
    for (const bool frame_over : {false, true}) {
        {
            Gate gate;
            const auto slow = own::start_reading([&](own::Reading&) { gate.pass(); own::publish(world(2)); });
            slow->wait();
            CHECK(gate.open && slow->scene.world);
        }
        Gate gate;
        (void)own::start_reading([&](own::Reading&) { gate.pass(); });
        own::finish_readings(frame_over);
        CHECK(gate.open);
    }
}

NXTEST(a_reading_that_throws) {
    const auto a = own::start_reading([](own::Reading&) { own::publish(world(2)); throw std::bad_alloc(); });
    const auto b = own::start_reading([](own::Reading&) { own::publish(world(3)); });
    own::finish_readings(true);
    CHECK(a->over && !a->scene.world);
    CHECK(b->scene.world && b->scene.world->draws.size() == 3);
}

namespace {
const char* g_fails = nullptr;
void no_memory(const char* step) { if (g_fails && std::string(step) == g_fails) throw std::bad_alloc(); }
}  // namespace

// No memory for the thread or for its queue: nothing was started, so nobody waits for it, and the caller reads by itself.
NXTEST(a_start_that_fails) {
    own::reading_start_for_test = no_memory;
    for (const char* step : {"thread", "queue"}) {
        own::stop_readings();                // so that the next one needs a new thread
        g_fails = step;
        bool read = false;
        CHECK(!own::start_reading([&](own::Reading&) { read = true; }));
        CHECK(!own::start_reading([&](own::Reading&) { read = true; }));
        g_fails = nullptr;
        own::finish_readings(true);          // comes back
        CHECK(!read);
        const auto next = own::start_reading([](own::Reading&) { own::publish(world(2)); });
        REQUIRE(next);
        own::finish_readings(true);
        CHECK(next->scene.world != nullptr);
    }
    own::reading_start_for_test = nullptr;
}

// Whatever a reading or a comparison throws, it is over, and the thread goes on.
NXTEST(nothing_that_is_thrown_ends_the_thread) {
    const std::function<void()> throws[] = {[] {}, [] { throw std::bad_alloc(); }, [] { throw 7; }};
    int compared = 0;
    for (const auto& in_reading : throws)
        for (const auto& in_comparison : throws) {
            const auto r = own::start_reading([&](own::Reading&) { own::publish(world(2)); in_reading(); }, [&](const own::FrameScene&) { ++compared; in_comparison(); });
            const auto next = own::start_reading([](own::Reading&) { own::publish(world(3)); });
            own::finish_readings(true);
            CHECK(r->over && (r->scene.world != nullptr) == (&in_reading == &throws[0]));
            CHECK(next->scene.world && next->scene.world->draws.size() == 3);
        }
    CHECK_EQ(compared, 9);
}

// The end of the game waits for what is being read and compared, and leaves out what has not begun.
NXTEST(the_end_of_the_thread) {
    own::stop_readings();                    // twice, and without one
    own::stop_readings();
    std::atomic<int> read{0}, compared{0};
    {
        Gate gate("its comparison");
        const auto r = own::start_reading([&](own::Reading&) { ++read; }, [&](const own::FrameScene&) { gate.pass(); ++compared; });
        r->wait();
        const auto never = own::start_reading([&](own::Reading&) { ++read; own::publish(world(2)); }, [&](const own::FrameScene&) { ++compared; });
        own::stop_readings();
        CHECK(gate.open && compared == 1 && read == 1);
        never->wait();                       // over too: nobody waits for ever
        CHECK(!never->scene.world);
    }
    const auto again = own::start_reading([&](own::Reading&) { own::publish(world(2)); });
    REQUIRE(again);
    own::finish_readings(true);
    CHECK(again->scene.world != nullptr);
}

// Something hangs: the log says who waits and what for, and nobody goes on before it is over.
NXTEST(a_thread_that_hangs) {
    for (const int who : {0, 1, 2, 3}) {
        std::function<void(const own::FrameScene&)> after;
        Gate gate(who == 3 ? "its comparison" : "the lamps", 3);              // three times, and it goes on waiting
        if (who == 3) after = [&](const own::FrameScene&) { gate.pass(); };    // the reading is over, and only the end of the game waits for the rest
        const auto r = own::start_reading([&, all = !after](own::Reading& now) { now.at = "the lamps"; if (all) gate.pass(); }, after);
        gate.reached.wait(false);            // one that has not begun is not read at the end
        if (who == 0) own::finish_readings(true);
        if (who == 1) r->wait();
        if (who >= 2) own::stop_readings();
        CHECK(gate.open);
        CHECK(gate.said >= 3);
    }
}

// Our renderer has the thread read unless it is told not to. The first test here: nothing has set the key yet.
NXTEST(the_thread_reads_by_default) {
    REQUIRE(!config_has("gfx", "own_reading_thread"));
    own::configure();
    CHECK(own::reading_mode() == own::ReadingMode::Off);     // without our renderer nobody reads
    config_set("gfx", "own_renderer", "true");
    own::configure();
    CHECK(own::reading_mode() == own::ReadingMode::Thread);
    config_set("gfx", "own_renderer", "false");
    own::configure();
    CHECK(own::reading_mode() == own::ReadingMode::Off);
}

// The game's draw step presents on its only way out. What is read must be over then, whether the runtime can present or not; without the setting nothing waits.
NXTEST(a_present_that_shows_nothing) {
    nvn::register_all_impls();
    const nvn::abi::Caller<void(NVNqueue*, NVNwindow*, int)> present(nvn::proc_address("nvnQueuePresentTexture"));
    for (const bool on : {true, false}) {
        config_set("gfx", "own_renderer", "true");
        config_set("gfx", "own_reading_thread", on ? "true" : "false");
        own::configure();
        CHECK(own::reading_mode() == (on ? own::ReadingMode::Thread : own::ReadingMode::Off));
        for (const bool throws : {false, true}) {    // the present returns early in any case: it has no queue
            Gate gate;
            const auto r = own::start_reading([&](own::Reading&) {
                own::publish(world(2));
                gate.pass();
                if (throws) throw std::bad_alloc();
            });
            gate.reached.wait(false);
            present(nullptr, nullptr, 0);
            CHECK_EQ(r->over.load(), on);
            CHECK_EQ(gate.open.load(), on);  // off: nobody waited, and the reading is still held
            gate.release();
            own::finish_readings(false);
            CHECK_EQ(r->scene.world != nullptr, !throws);
            const auto next = own::start_reading([](own::Reading&) { own::publish(world(3)); });
            own::finish_readings(false);
            CHECK(next->scene.world != nullptr);
        }
    }
    config_set("gfx", "own_reading_check", "true");
    own::configure();
    CHECK(own::reading_mode() == own::ReadingMode::Check);
    config_set("gfx", "own_reading_thread", "true");
    own::configure();
    CHECK(own::reading_mode() == own::ReadingMode::Check);   // the test goes before the thread
    config_set("gfx", "own_snapshot", "x");  // the game's thread reads, or the snapshot would be of another moment
    own::configure();
    CHECK(own::reading_mode() == own::ReadingMode::Off);
    config_set("gfx", "own_snapshot", "");
    config_set("gfx", "own_reading_check", "false");
    config_set("gfx", "own_renderer", "false");
    own::configure();
    CHECK(own::reading_mode() == own::ReadingMode::Off);
}

// A scene that is read a second time to compare the two says nothing new of its view: else the picture after it would start anew once more.
NXTEST(marks_of_a_second_reading) {
    constexpr uint64_t kView = 0x7001;
    const auto later = [&] {
        own::FrameScene s, *before = own::scene_of_graph(&s);
        own::publish(world(1, kView));
        own::scene_of_graph(before);
        return s;
    };
    const auto first = own::start_reading([&](own::Reading&) { own::publish(world(1, kView, true)); });
    own::finish_readings(true);
    CHECK(own::marks_waiting(first->scene).cut && own::marks_waiting(later()).cut);
    own::marks_drawn(first->scene);
    CHECK(!own::marks_waiting(later()).any());
    std::atomic<int> compared{0};
    const auto again = own::start_reading([&](own::Reading&) { own::publish(world(1, kView, true)); }, [&](const own::FrameScene& s) {
        CHECK(s.world && s.world->cut);
        ++compared;
    });
    own::finish_readings(true);
    CHECK(again->scene.world && again->scene.world->cut);
    CHECK(!own::marks_waiting(later()).any());
    (void)own::start_reading([](own::Reading&) {});         // the comparison is over before the next one is read
    own::finish_readings(true);
    CHECK_EQ(compared.load(), 1);
}

NXTEST(every_difference_is_seen) {
    using own::Scene, own::Characters, own::Light;
    const auto make = [] {
        own::FrameScene f;
        auto w = world(3);
        w->shadow_draws.resize(2);
        w->sun_maps.resize(4);
        w->clear_draws.resize(2);
        w->water_draws.resize(2);
        w->clear_looks.resize(2);
        w->openings.resize(2);
        w->spots.resize(2);
        w->sheets.resize(2);
        w->sheets[1].lines.resize(2);
        w->crowds.resize(2);
        for (auto& i : w->crowds) i.people = std::make_shared<std::vector<own::CrowdPerson>>(3);
        w->instances.resize(4);
        w->materials.resize(2);
        w->capsules.resize(2);
        w->sight = std::make_shared<own::Sight>();
        auto c = std::make_shared<Characters>();
        c->materials.resize(2);
        c->colors.resize(2);
        c->meshes.resize(2);
        c->bones.resize(3);
        c->unknown_types = {1, 2};
        auto l = std::make_shared<Light>();
        l->local.resize(2);
        l->dome = std::make_shared<own::Dome>();
        f.world = w;
        f.characters = c;
        f.light = l;
        return f;
    };
    const auto count = [&](const char* name, uint32_t expected, const std::function<void(own::FrameScene&)>& change) {
        const own::FrameScene a = make();
        own::FrameScene b = make();
        change(b);
        std::string ab, ba;
        const uint32_t n = own::differences(a, b, ab), m = own::differences(b, a, ba);
        if (n != expected || m != expected) std::printf("      %s: %u and %u differences, not %u: %s\n", name, n, m, expected, ab.c_str());
        CHECK_EQ(n, expected);
        CHECK_EQ(m, expected);
        CHECK_EQ(ab.empty(), !expected);
    };
    count("nothing", 0, [](own::FrameScene&) {});
    count("order", 0, [](own::FrameScene& f) { f.order = 7; });   // each reading has its own
    count("no world", 1, [](own::FrameScene& f) { f.world = nullptr; });
    count("no people", 1, [](own::FrameScene& f) { f.characters = nullptr; });
    count("no light", 1, [](own::FrameScene& f) { f.light = nullptr; });
    count("effects", 1, [](own::FrameScene& f) { f.effects = std::make_shared<own::Effects>(); });
    // Two readings that failed: what is known of their scene still counts, and not that each has it in a place of its own.
    const auto lost = [&](uint64_t view, bool cut, bool anew) {
        return [=](own::FrameScene& f) {
            const auto marks = std::make_shared<Scene>();
            marks->view_id = view;
            marks->cut = cut;
            marks->anew = anew;
            f.world = nullptr;
            f.lost = marks;
        };
    };
    own::FrameScene one, other, none;
    std::string where;
    lost(5, true, false)(one);
    for (const auto& [change, expected] : {std::pair{lost(5, true, false), 0u}, {lost(6, true, false), 1u}, {lost(5, false, false), 1u}, {lost(5, true, true), 1u}}) {
        change(other);
        const uint32_t n = own::differences(one, other, where), m = own::differences(other, one, where);
        CHECK_EQ(n, expected);
        CHECK_EQ(m, expected);
    }
    const uint32_t only_one = own::differences(one, none, where);
    CHECK_EQ(only_one, 1u);
#define W(expected, change) count(#change, expected, [](own::FrameScene& f) { auto s = std::make_shared<Scene>(*f.world); s->change; f.world = s; })
    W(1, width = 5);
    W(1, height = 5);
    W(1, view_projection[7] = 1);
    W(1, jitter[1] = 1);
    W(1, previous_view_projection[15] = 3);
    W(1, has_previous = true);
    W(1, cut = true);
    W(1, anew = true);
    W(1, unblurred = true);
    W(1, view_id = 9);
    W(1, draws[1].first_instance = 3);
    W(1, draws[2].dots = 3);
    W(1, draws[2].sizes = own::Sizes::Uneven);
    W(1, draws[0].geometry.index_address = 3);
    W(1, draws[0].geometry.pivot.address = 3);
    W(1, draws[0].bounds.center[1] = 3);
    W(2, draws.resize(5));
    W(1, sun.clip[4][7] = 1);
    W(1, sun.area[4] = 1);
    W(1, sun.rotate_from = 5);
    W(1, sun.count = 4);
    W(1, sun_shadows = false);
    W(1, empty_sun_world = true);
    W(1, people_cast = false);
    W(1, self_shadows = 1);
    W(1, personal[0].clip[11] = 1);
    W(1, personal[15].fade = 1);
    W(1, self_turn = 1);
    W(1, shadow_draws[1].instance_count = 3);
    W(1, sun_maps[2] = 3);
    W(1, clear_draws[1].instance_count = 3);
    W(1, water_draws[1].instance_count = 3);
    W(1, surfaces.reflection.trace = 8);
    W(1, clear_looks[1].people = 3);
    W(1, openings[1].first_instance = 3);
    W(2, openings.clear());
    W(1, spots[1].to_box[7] = 3);
    W(2, spots.clear());
    W(1, sheets[1].lines[1].tip[2] = 1);
    W(1, sheets[0].color[3] = 0.5f);
    W(2, sheets.clear());
    W(1, crowds[1].stamp = 5);
    W(1, crowds[0].first_picture = 5);
    W(1, crowds[1].people = nullptr);
    W(1, crowds[1].people = std::make_shared<std::vector<own::CrowdPerson>>(2));
    W(1, crowds.pop_back());
    W(1, instances[3].world[11] = 1);
    W(1, instances[3].mover = 1);
    W(4, instances.clear());
    W(1, materials[1].cut_out = !s->materials[1].cut_out);
    W(1, materials[1].extra[9] = 5);
    W(1, capsules[1].radius = 5);
    W(1, time = 1);
    W(1, wind[3] = 1);
    W(1, pushes.count = 1);
    W(1, pushes.clock = 1);
    W(1, pushes.emptied = 1);
    W(1, near_fade[1] = 1);
    W(1, clear_unsupported = 1);
    W(1, unread = 1);
    W(1, partly = 1);
    W(1, objects = 1);
    W(1, unsupported = 1);
    W(1, invalid = 1);
    W(1, in_sun_lists = 1);
    W(1, early_edges = true);
    W(1, open = true);
    W(1, lacking = true);
    W(1, sight.reset());
    W(1, sight = [] { auto v = std::make_shared<own::Sight>(); v->covered[31] = 1; return v; }());
#undef W
#define C(expected, change) count(#change, expected, [](own::FrameScene& f) { auto s = std::make_shared<Characters>(*f.characters); s->change; f.characters = s; })
    C(1, materials[1].id = 5);
    C(1, colors.pop_back());
    C(1, meshes[1].material_index = 5);
    C(2, bones.resize(1));
    C(1, unknown_types[1] = 5);
    C(1, shadow_strength = 0.5f);
    C(1, sun_weight = 0.5f);
    C(1, time = 0.5f);
    C(1, rim_gain = 0.5f);
    C(1, acted_share = 0.5f);
    C(1, fading_lines = 0.5f);
    C(1, has_settings = true);
    C(1, dissolve_noise = 5);
    C(1, cloth_grain = 5);
    C(1, shade_tint = 5);
    C(1, light_issue = Characters::LightIssue::Modes);
    C(1, main_mode = 3);
    C(1, actor_mode = 5);
    C(1, light.lamps[3] = 5);
    C(1, meshes[1].scenery = true);
    C(1, meshes[1].dots = 3);
    C(1, meshes[1].sun_maps = 2);
    C(1, meshes[1].lamp_maps = 2);
    C(1, lamps.push_back({{1, 2, 3}, 4, true}));
    C(1, lamp_filter.points = 16);
    C(1, lamp_shapes = 1);
    C(1, meshes[1].height_scale = 2);
    C(1, colors[1].flash = 2);
    C(1, colors[1].keeps_color = true);
    C(1, actor_pass = true);
    C(1, sun_lists = true);
    C(1, sun_unreadable = true);
    C(1, first_sun_color = 5);
    C(1, sun_rows[4] = 5);
    C(1, sun_shapes = 5);
    C(1, without_shape = 5);
    C(1, missing_example = 5);
    C(1, fine_shapes = 5);
    C(1, multiple_levels = 5);
    C(1, figures.strength = 0.5f);
    C(1, mask_rows = 1);
    C(1, mask_shapes = 1);
    C(1, objects = 5);
    C(1, unsupported = 5);
    C(1, invalid = 5);
    C(1, in_shadow_lists = 5);
#undef C
#define L(expected, change) count(#change, expected, [](own::FrameScene& f) { auto s = std::make_shared<Light>(*f.light); s->change; f.light = s; })
    L(1, sun_color[2] = 5);
    L(1, exposure = 5);
    L(1, irradiance = 5);
    L(1, up_weights[1] = 5);
    L(1, dome = nullptr);
    L(1, dome = [] { own::Dome d; d.rg[7] = 1; return std::make_shared<const own::Dome>(d); }());
    L(1, local.pop_back());
#undef L
}

// A picture that stays away is told once, also after a pause, and one that is only late never.
NXTEST(long_missing_pictures) {
    using own::LongMissing;
    const auto told = [](LongMissing& m, uint64_t handle, uint32_t from, uint32_t frames) {
        uint32_t n = 0;
        for (uint32_t i = 0; i < frames; ++i) {
            n += m.tell(handle, from + i);
            n += m.tell(handle, from + i);                // a second question in the same frame counts for nothing
        }
        return n;
    };
    LongMissing m;
    CHECK_EQ(told(m, 1, 1, LongMissing::kFrames - 1), 0u);
    CHECK_EQ(told(m, 1, LongMissing::kFrames, 1), 1u);
    CHECK_EQ(told(m, 1, 1000, 500), 0u);                  // after a pause, as in a menu
    CHECK_EQ(told(m, 2, 2000, 100) + told(m, 2, 2200, 100), 0u);      // it came in between
    CHECK_EQ(told(m, 3, UINT32_MAX - 10, LongMissing::kFrames), 1u);  // over the end of the numbers

    // Many that wait at the same time: the ones over the limit are not counted. Once they wait no longer, there is room again, and what was told stays so.
    for (uint64_t h = 0; h < 2 * LongMissing::kWaiting; ++h) CHECK(!m.tell(100 + h, 5000));
    CHECK_EQ(told(m, 9000, 5001, 3), 0u);
    CHECK_EQ(told(m, 9000, 6000, LongMissing::kFrames), 1u);
    CHECK_EQ(told(m, 1, 7000, LongMissing::kFrames), 0u);
    for (uint64_t h = 0; !m.full() && h < 100; ++h) told(m, 20000 + h, 8000, LongMissing::kFrames);
    CHECK(m.full());
    CHECK_EQ(told(m, 30000, 9000, LongMissing::kFrames), 0u);
}
