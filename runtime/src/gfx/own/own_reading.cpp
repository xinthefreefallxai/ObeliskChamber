// SPDX-License-Identifier: GPL-3.0-or-later
// The thread that reads the game's scene for our own renderer (nxrt/own_reading.h), and the comparison of two readings.
#include "nxrt/own_reading.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

#include "nxrt/log.h"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";
using Clock = std::chrono::steady_clock;

struct Time {                             // since the last line of the log. Any thread
    std::atomic<uint64_t> sum{0}, longest{0};
    void add(Clock::time_point since) {
        const auto ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - since).count());
        sum += ns;
        for (uint64_t l = longest.load(); l < ns && !longest.compare_exchange_weak(l, ns);) {}
    }
    double mean(uint32_t n) { return static_cast<double>(sum.exchange(0)) * 1e-6 / std::max(n, 1u); }
    double most() { return static_cast<double>(longest.exchange(0)) * 1e-6; }
};
Time g_until_begun, g_took, g_until_over, g_waited, g_render_waited;
std::atomic<uint32_t> g_given{0}, g_empty{0}, g_not_given{0}, g_compared{0}, g_different{0}, g_values{0}, g_second{0};

struct Job {
    std::shared_ptr<Reading> to;
    ReadingWork read;
    std::function<void(const FrameScene&)> after;
    Clock::time_point given;
};
void lost(const char* why) {
    static std::atomic<uint32_t> n{0};
    if (const uint32_t k = ++n; k == 1 || k % 1000 == 0) say_quietly([&] { NXLOG_W(kTag, "reading thread: a scene is lost (%u so far): %s", k, why); });
}
void read(Job& j) noexcept {
    const auto t0 = Clock::now();
    g_until_begun.add(j.given);
    scene_of_graph(&j.to->scene);
    const char* why = nullptr;
    char text[160];
    try {
        j.read(*j.to);
    } catch (const std::exception& e) {      // no memory for it, say
        std::snprintf(text, sizeof text, "%s", e.what());
        why = text;
    } catch (...) {
        why = "an exception of an unknown type";
    }
    scene_of_graph(nullptr);
    if (why) {
        j.to->scene = {};
        lost(why);
    }
    g_empty += !j.to->scene.world;
    g_took.add(t0);
    g_until_over.add(j.given);
}
void compare(Job& j) noexcept {
    try {
        j.after(j.to->scene);
    } catch (...) {
        static std::atomic<uint32_t> n{0};
        if (const uint32_t k = ++n; k == 1 || k % 1000 == 0) say_quietly([&] { NXLOG_W(kTag, "reading thread: a comparison did not end (%u so far)", k); });
    }
}

}  // namespace

// The thread and what waits for it.
struct ReadingLine {
    std::mutex mutex;                        // of all below
    std::condition_variable more, changed;   // for the thread; for those who wait for it
    std::deque<Job> jobs;
    uint32_t left = 0;                       // readings that are not over, those in `jobs` too
    std::shared_ptr<Reading> now;            // the one that the thread is at, up to the end of its comparison
    Beside* beside = nullptr;                // given and not begun
    bool at_beside = false;
    bool stop = false;
    std::thread thread;

    void run() {
        say_quietly([] { log_set_thread_name("own-read"); });
        std::unique_lock<std::mutex> lk(mutex);
        for (;;) {
            more.wait(lk, [&] { return stop || !jobs.empty() || beside; });
            if (jobs.empty() && stop) return;
            if (jobs.empty()) {                  // a scene comes first: the game's thread waits for it
                Beside& b = *std::exchange(beside, nullptr);
                b.at_.store(Beside::kBegun, std::memory_order_relaxed);
                at_beside = true;
                lk.unlock();
                try {
                    b.work_();
                } catch (...) {
                    b.thrown_ = std::current_exception();
                }
                lk.lock();
                at_beside = false;
                b.at_.store(Beside::kOver, std::memory_order_release);   // from here on it may be gone
                changed.notify_all();
                continue;
            }
            Job j = std::move(jobs.front());
            jobs.pop_front();
            now = j.to;
            const bool wanted = !stop;       // at the end nobody shows what has not begun
            lk.unlock();
            if (wanted) read(j);
            lk.lock();
            j.to->over.store(true, std::memory_order_release);
            --left;
            changed.notify_all();
            lk.unlock();
            j.to->at.store("its comparison", std::memory_order_relaxed);
            if (wanted && j.after) compare(j);
            j = {};
            lk.lock();
            now = nullptr;
            changed.notify_all();
        }
    }
    // However long it takes: nobody may go on while the game's memory is being read. The log says what hangs.
    template<class F> void wait(std::unique_lock<std::mutex>& lk, const char* who, F done) {
        if (reading_waits_for_test) reading_waits_for_test(who);
        for (std::chrono::milliseconds more_time = reading_hangs_after, all{0}; !changed.wait_for(lk, more_time, done); more_time *= 2) {
            all += more_time;
            const char* at = at_beside ? "what it does for the render thread" : now ? now->at.load(std::memory_order_relaxed) : "the start of the thread";
            const uint32_t n = left;
            lk.unlock();
            say_quietly([&] { NXLOG_E(kTag, "%s has waited %.1f s for the reading thread, which is at %s (%u scenes left)", who, static_cast<double>(all.count()) * 1e-3, at, n); });
            lk.lock();
        }
    }
};
namespace {
using Line = ReadingLine;
std::atomic<Line*> g_line{nullptr};          // null until the first reading is started: who only waits makes none
Line& line() {
    static Line& l = [] () -> Line& {        // no destructor at the end of the process: stop_readings ends the thread
        if (reading_start_for_test) reading_start_for_test("line");
        auto* made = new Line;
        g_line.store(made, std::memory_order_release);
        return *made;
    }();
    return l;
}

// Counts the differences of one kind of thing and names the first.
struct Differences {
    uint32_t n = 0;
    std::string& where;
    void add(const char* name, uint32_t count, size_t first) {
        if (!count) return;
        n += count;
        where += (where.empty() ? "" : ", ") + std::string(name) + " " + std::to_string(count) + (first == SIZE_MAX ? "" : " (first " + std::to_string(first) + ")");
    }
    template<class T> void one(const char* name, const T& a, const T& b) { add(name, !(a == b), SIZE_MAX); }
    template<class T> void list(const char* name, const std::vector<T>& a, const std::vector<T>& b) {
        const size_t both = std::min(a.size(), b.size());
        auto count = static_cast<uint32_t>(std::max(a.size(), b.size()) - both);
        size_t first = both;
        for (size_t i = both; i-- > 0;)
            if (!(a[i] == b[i])) ++count, first = i;
        add(name, count, first);
    }
};
}  // namespace

std::chrono::milliseconds reading_hangs_after{1000};
void (*reading_start_for_test)(const char* step) = nullptr;
void (*reading_waits_for_test)(const char* who) = nullptr;

void Reading::wait() {
    if (over.load(std::memory_order_acquire)) return;
    const auto t0 = Clock::now();
    Line& l = line();
    std::unique_lock<std::mutex> lk(l.mutex);
    l.wait(lk, "the render thread", [&] { return over.load(std::memory_order_relaxed); });
    g_render_waited.add(t0);
}

bool Beside::give(std::function<void()> work) {
    Line* const l = g_line.load(std::memory_order_acquire);
    if (!l || at_.load(std::memory_order_relaxed) != kNothing) return false;
    const std::lock_guard<std::mutex> lk(l->mutex);
    if (l->stop || !l->thread.joinable() || l->left || l->now || l->beside || l->at_beside) return false;
    work_ = std::move(work);
    at_.store(kGiven, std::memory_order_relaxed);
    l->beside = this;
    l->more.notify_one();
    return true;
}

bool Beside::leave() noexcept {
    const uint8_t at = at_.load(std::memory_order_acquire);
    if (at == kNothing || at == kOver) return false;
    Line& l = line();                        // it is there: something was given to it
    std::unique_lock<std::mutex> lk(l.mutex);
    if (l.beside == this) {
        l.beside = nullptr;
        return true;
    }
    l.wait(lk, "the render thread", [&] { return at_.load(std::memory_order_relaxed) == kOver; });
    return false;
}

bool Beside::finish() {
    const bool here = leave();
    if (at_.exchange(kNothing, std::memory_order_acquire) == kNothing) return false;
    const auto work = std::exchange(work_, nullptr);
    if (here) work();
    if (const std::exception_ptr thrown = std::exchange(thrown_, nullptr)) std::rethrow_exception(thrown);
    return !here;
}

std::shared_ptr<Reading> start_reading(ReadingWork read, std::function<void(const FrameScene&)> after) {
    try {
        auto r = std::make_shared<Reading>();
        r->scene.again = static_cast<bool>(after);
        Job j = {r, std::move(read), std::move(after), Clock::now()};
        Line& l = line();
        const std::lock_guard<std::mutex> lk(l.mutex);
        if (l.stop) return nullptr;
        if (!l.thread.joinable()) {
            if (reading_start_for_test) reading_start_for_test("thread");
            l.thread = std::thread([&l] { l.run(); });
        }
        if (reading_start_for_test) reading_start_for_test("queue");
        l.jobs.push_back(std::move(j));
        ++l.left;                            // last: what threw before leaves nothing that anybody waits for
        l.more.notify_one();
        ++g_given;
        return r;
    } catch (const std::exception& e) {
        static std::atomic<uint32_t> n{0};
        if (const uint32_t k = ++n; k == 1 || k % 1000 == 0) say_quietly([&] { NXLOG_W(kTag, "reading thread: a scene could not be given to it (%u so far): %s", k, e.what()); });
        return nullptr;
    }
}

void finish_readings(bool frame_over) {
    Line* const made = g_line.load(std::memory_order_acquire);
    if (!made) return;
    {
        Line& l = *made;
        std::unique_lock<std::mutex> lk(l.mutex);
        if (l.left) {
            g_second += !frame_over;
            const auto t0 = Clock::now();
            l.wait(lk, "the game's thread", [&] { return !l.left; });
            g_waited.add(t0);
        }
    }
    if (!frame_over) return;
    static uint32_t frames = 0;              // only the thread that presents comes here
    const uint32_t given = g_given.load(std::memory_order_relaxed);
    if (!given || ++frames % 300) return;
    const uint32_t n = g_given.exchange(0), compared = g_compared.exchange(0), different = g_different.exchange(0), values = g_values.exchange(0);
    const double begun = g_until_begun.mean(n), took = g_took.mean(n), over = g_until_over.mean(n), waited = g_waited.mean(n), render = g_render_waited.mean(n);
    say_quietly([&] {
        NXLOG_I(kTag, "reading thread: %u scenes, begun %.3f ms after they were given, longest %.3f, reading took %.3f, longest %.3f, over %.3f after they were given, longest %.3f; the game's thread waited %.3f ms at the "
                "end of its frame, longest %.3f, the render thread %.3f, longest %.3f; nothing read %u, not given %u, another picture waited %u", n, begun, g_until_begun.most(), took, g_took.most(), over,
                g_until_over.most(), waited, g_waited.most(), render, g_render_waited.most(), g_empty.exchange(0), g_not_given.exchange(0), g_second.exchange(0));
        if (compared) NXLOG_I(kTag, "reading thread: %u scenes compared with the game's thread's, %u differ, in %u things", compared, different, values);
    });
}

void stop_readings() {
    Line* const made = g_line.load(std::memory_order_acquire);
    if (!made) return;
    Line& l = *made;
    std::thread ended;
    {
        std::unique_lock<std::mutex> lk(l.mutex);
        if (!l.thread.joinable()) return;
        l.stop = true;
        l.more.notify_one();
        l.wait(lk, "the end of the game", [&] { return !l.left && !l.now; });
        ended = std::move(l.thread);
    }
    ended.join();
    const std::lock_guard<std::mutex> lk(l.mutex);
    l.stop = false;
}

void draw_step(bool ends) {
    static std::atomic<int64_t> begun{0};
    const int64_t now = Clock::now().time_since_epoch().count();
    if (!ends) return begun.store(now, std::memory_order_relaxed);
    static std::array<float, 300> ms;        // only the thread that presents comes here
    static uint32_t n = 0;
    const int64_t t0 = begun.exchange(0, std::memory_order_relaxed);
    if (!t0) return;
    ms[n++] = std::chrono::duration<float, std::milli>(Clock::duration(now - t0)).count();
    if (n < ms.size()) return;
    n = 0;
    float sum = 0;
    for (const float v : ms) sum += v;
    std::ranges::sort(ms);
    say_quietly([&] {
        NXLOG_I(kTag, "draw step: mean %.3f ms, half of them under %.3f, 99 of 100 under %.3f, longest %.3f (%zu frames, reading: %s)", static_cast<double>(sum) / static_cast<double>(ms.size()),
                static_cast<double>(ms[ms.size() / 2]), static_cast<double>(ms[ms.size() * 99 / 100]), static_cast<double>(ms.back()), ms.size(),
                reading_mode() == ReadingMode::Thread ? "by the thread" : reading_mode() == ReadingMode::Check ? "twice" : "by the game's thread");
    });
}

void reading_not_given() { ++g_not_given; }

void reading_compared(uint32_t different) {
    ++g_compared;
    g_different += different != 0;
    g_values += different;
}

bool same_cubes(const LightCubes& a, const LightCubes& b) {
    const auto same = [](const auto& x, const auto& y) { return x == y || (x && y && x->texels == y->texels); };
    if (a.rooms.size() != b.rooms.size()) return false;
    LightCubes c = a;
    for (int i = 0; i < 2; ++i)
        if (same(a.glow[i], b.glow[i])) c.glow[i] = b.glow[i];
    for (size_t i = 0; i < a.rooms.size(); ++i)
        if (same(a.rooms[i].pictures, b.rooms[i].pictures)) c.rooms[i].pictures = b.rooms[i].pictures;
    return c == b;
}

uint32_t differences(const FrameScene& a, const FrameScene& b, std::string& where) {
    Differences d{0, where};
    d.one("a world at all", !a.world, !b.world);
    d.one("a scene that was lost", !a.lost, !b.lost);
    if (a.lost && b.lost) d.one("marks of a scene that was lost", a.lost->view_id == b.lost->view_id && a.lost->cut == b.lost->cut && a.lost->anew == b.lost->anew, true);
    d.one("people at all", !a.characters, !b.characters);
    d.one("light at all", !a.light, !b.light);
    d.one("picture settings", a.effects, b.effects);      // read once for both
    if (a.world && b.world) {
        const Scene &x = *a.world, &y = *b.world;
        // A structured binding cannot include both SceneMarks and the derived fields.
        // Reject an extra aggregate member until it is compared and tested below.
        static_assert(![]<class T>() { return requires { T{
            {}, {}, {}, {}, {}, {}, {}, {}, {},  // marks through draws
            {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {},  // empty_sun_world through openings
            {}, {}, {}, {}, {}, {}, {}, {}, {},  // instances through near_fade
            {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {},  // clear_unsupported through lacking
            {}
        }; }; }.template operator()<Scene>(), "Compare the new Scene field in every_difference_is_seen");
        d.one("size", x.width == y.width && x.height == y.height, true);
        d.one("camera", std::equal(std::begin(x.view_projection), std::end(x.view_projection), y.view_projection) && std::equal(std::begin(x.jitter), std::end(x.jitter), y.jitter), true);
        d.one("last camera", x.has_previous == y.has_previous &&
              std::equal(std::begin(x.previous_view_projection), std::end(x.previous_view_projection), y.previous_view_projection), true);
        d.one("marks", x.cut == y.cut && x.anew == y.anew && x.unblurred == y.unblurred && x.view_id == y.view_id, true);
        d.list("draws", x.draws, y.draws);
        d.one("sun map fits", x.sun, y.sun);
        d.one("sun shadows", x.sun_shadows == y.sun_shadows && x.empty_sun_world == y.empty_sun_world && x.people_cast == y.people_cast, true);
        d.one("shadows on themselves", x.self_shadows == y.self_shadows && x.self_turn == y.self_turn &&
              std::equal(std::begin(x.personal), std::end(x.personal), y.personal), true);
        d.list("shadow draws", x.shadow_draws, y.shadow_draws);
        d.list("places in the sun's maps", x.sun_maps, y.sun_maps);
        d.list("see-through draws", x.clear_draws, y.clear_draws);
        d.list("water reflection draws", x.water_draws, y.water_draws);
        d.list("see-through looks", x.clear_looks, y.clear_looks);
        d.list("openings", x.openings, y.openings);
        d.list("dark spots", x.spots, y.spots);
        d.list("light behind weapons", x.sheets, y.sheets);
        d.one("crowds", std::ranges::equal(x.crowds, y.crowds, [](Crowd a, const Crowd& b) {   // each thread keeps the people in a list of its own
            const bool people = a.people && b.people ? a.people->size() == b.people->size() : a.people == b.people;
            a.people = b.people;
            return people && a == b;
        }), true);
        d.list("places", x.instances, y.instances);
        d.list("materials", x.materials, y.materials);
        d.list("capsules", x.capsules, y.capsules);
        d.one("clock", x.time, y.time);
        d.one("wind", std::equal(std::begin(x.wind), std::end(x.wind), y.wind), true);
        d.one("pushes", x.pushes, y.pushes);
        d.one("fading", std::equal(std::begin(x.near_fade), std::end(x.near_fade), y.near_fade), true);
        d.one("counts", x.clear_unsupported == y.clear_unsupported && x.unread == y.unread && x.partly == y.partly && x.open == y.open && x.lacking == y.lacking && x.objects == y.objects && x.unsupported == y.unsupported &&
              x.invalid == y.invalid && x.in_sun_lists == y.in_sun_lists, true);
        d.one("surfaces", x.surfaces, y.surfaces);
        d.one("hidden ground", x.sight && y.sight ? *x.sight == *y.sight : x.sight == y.sight, true);
        d.one("early edges", x.early_edges, y.early_edges);
    }
    if (a.characters && b.characters) {
        const Characters &x = *a.characters, &y = *b.characters;
        // All that Characters has, so that this does not compile with a new member: compare it below, and change it in every_difference_is_seen. Not compared: palettes,
        // which only the reader looks things up in.
        [[maybe_unused]] const auto& [lamps, lamp_filter, lamp_shapes, light, actor_pass, sun_lists, sun_unreadable, first_sun_color, fine_shapes, multiple_levels, sun_rows, sun_shapes, without_shape, missing_example, materials, colors, meshes, bones, figures, mask_shapes, mask_rows, palettes,
                                      shadow_strength, sun_weight, time, rim_gain, acted_share, fading_lines, has_settings, light_issue, main_mode, actor_mode, shade_tint, dissolve_noise, cloth_grain, unknown_types, objects, unsupported,
                                      invalid, in_shadow_lists] = x;
        d.list("people's materials", x.materials, y.materials);
        d.list("people's colours", x.colors, y.colors);
        d.list("people's meshes", x.meshes, y.meshes);
        d.list("bones", x.bones, y.bones);
        d.list("people's unknown types", x.unknown_types, y.unknown_types);
        d.one("people's settings", x.shadow_strength == y.shadow_strength && x.sun_weight == y.sun_weight && x.time == y.time && x.rim_gain == y.rim_gain && x.acted_share == y.acted_share && x.fading_lines == y.fading_lines &&
              x.has_settings == y.has_settings && x.dissolve_noise == y.dissolve_noise && x.cloth_grain == y.cloth_grain && x.shade_tint == y.shade_tint, true);
        d.one("people's light", x.light == y.light && x.light_issue == y.light_issue && x.main_mode == y.main_mode && x.actor_mode == y.actor_mode, true);
        d.one("people in the sun's maps", x.actor_pass == y.actor_pass && x.sun_lists == y.sun_lists && x.sun_unreadable == y.sun_unreadable && x.first_sun_color == y.first_sun_color && std::equal(std::begin(x.sun_rows), std::end(x.sun_rows), y.sun_rows) &&
              x.sun_shapes == y.sun_shapes && x.without_shape == y.without_shape && x.missing_example == y.missing_example, true);
        d.one("people's shadows from lamps", x.lamps == y.lamps && x.lamp_filter == y.lamp_filter && x.lamp_shapes == y.lamp_shapes, true);
        d.one("figures behind walls", x.figures == y.figures && x.mask_shapes == y.mask_shapes && x.mask_rows == y.mask_rows, true);
        d.one("people's counts", x.fine_shapes == y.fine_shapes && x.multiple_levels == y.multiple_levels && x.objects == y.objects && x.unsupported == y.unsupported && x.invalid == y.invalid &&
              x.in_shadow_lists == y.in_shadow_lists, true);
    }
    if (a.light && b.light) {
        d.list("lamps", a.light->local, b.light->local);
        if (!(a.light->local == b.light->local)) return d.n;
        Light l = *a.light;                   // each thread keeps a lookup of its own, so what is in them counts
        if (l.dome && b.light->dome && l.dome->rg == b.light->dome->rg) l.dome = b.light->dome;
        if (l.cubes && b.light->cubes && same_cubes(*l.cubes, *b.light->cubes)) l.cubes = b.light->cubes;
        d.one("light", l, *b.light);
    }
    return d.n;
}

}  // namespace nxrt::own
