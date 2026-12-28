// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer, the game's side: follows the game's render graph pass by pass and marks in its command stream where
// our picture belongs (nxrt/own_takeover.h).
//
// The game draws its menus, HUD and text into a layer of their own and blends that layer over the finished 3D picture at the end of the
// graph. The finished picture is what the tone curve's pass, and the sharpening pass after it, write. So ours goes in after those and before
// the first pass that reads their picture: the copy for the 2D effects, or the 2D layer's own last pass. A graph without a 3D scene has none
// of these marks and is left alone, and so is a graph whose scene we could not read. ObeliskChamber_own_graph.h says which graph may have our picture,
// and which can do without the game's scene. A graph that is not understood runs as the game made it, and the log says why.
//
// What the game draws into its scene for the player to read the board (cells, cursors, health bars) goes into our scene instead: marks say where those
// passes begin and end, and the render thread gives their draws another target.
//
// [gfx] own_renderer_only with own_renderer_uncalled: once our picture has taken the place of the game's, the passes that do nothing but record draws
// of its scene are not called any more. In any other case nothing is changed in the game. The hooks run on the thread that records the graph and do nothing while the
// game's picture is shown.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "ObeliskChamber_own_graph.h"
#include "ObeliskChamber_own_guard.h"
#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_sight.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_scene.h"
#include "nxrt/own_takeover.h"

namespace nxrt::games::ObeliskChamber {
namespace {
constexpr const char* kTag = "own";
using own_read::Addr;
using own_read::kMain;
using own_graph::Kind;
using own_graph::Plan;
using own::Shown;

struct Graph {
    Addr stack = 0;                              // the stack pointer at the entry
    Addr graph = 0;
    uint32_t pass = 0;                           // the pass being recorded, from main (0: none)
    Addr command = 0;                            // its NVNcommandBuffer
    std::shared_ptr<own::GraphFrame> marks;      // made at the graph's first mark
    own::FrameScene read;                        // what the readers publish while it is recorded
    Addr hidden = 0;                          // if active, the depth hook must have read this exact field
    std::shared_ptr<own::Reading> reading;       // or another thread reads it ([gfx] own_reading_thread)
    std::shared_ptr<const own::FrameScene> scene;   // the one or the other, for the Place mark
    bool ours = false;                           // it may have our picture. Else it runs without a mark
    bool free = false;                           // nobody else needs the game's scene
    bool held = false;                           // it has no scene, the game shows the last one's picture
    size_t next = 0;                             // the number of the pass that comes next
    bool ran = false;                            // ... its code was called
    bool sparse = false;                         // the passes that only draw it are not called
    bool told = false;                           // ... and the render thread knows (NotCalled)
    bool short_depth = false;                    // ... and the depth pass is over once our scene is read
    bool begun = false;                          // the pass has a SceneBegin mark
    bool marking = false;                        // ... a Marks or MarksOver mark
    bool finished = false, placed = false;
    bool finishing = false;                      // a pass that finishes the picture has run, and its Finished mark is still to come
    bool unmarked = false;                       // a mark found no recording
    Shown none = Shown::NotRead;                 // why there is no world of its scene (own::why_none)
    uint32_t frame = 0;                          // the game's
    Shown theirs = Shown::Nothing;               // why its picture stays the game's. Nothing: it need not
};
constexpr size_t kDepth = 4;                     // graphs do not nest in what was seen
thread_local std::array<Graph, kDepth> t_graphs;  // by guest thread: each is one host thread for as long as it lives (kernel/thread.cpp)
thread_local size_t t_depth = 0;
thread_local std::array<std::unique_ptr<own_graph::Look>, kDepth> t_looks;   // made with the first graph that is looked at

std::array<own::PassHabit, std::size(own_graph::kPassKinds)> g_habits;
std::array<uint32_t, 4> g_hooks = {};
std::atomic<uint32_t> g_no_recording{0};
std::atomic<bool> g_changed{false};               // a graph changed while it ran: from then on every pass is called
constexpr uint32_t kLookEvery = 300;              // of so many graphs one has all its passes called, for own::PassHabit to look at them
std::atomic<Addr> g_nothing{0};                  // a function for the game to call instead of a pass

Graph* current() { return t_depth ? &t_graphs[t_depth - 1] : nullptr; }

bool mark(Graph& g, own::Mark m, std::shared_ptr<const own::FrameScene> scene = nullptr, own::PassHabit* habit = nullptr) {
    if (!g.marks) g.marks = own::new_graph_frame();
    if (g.command && own::put_mark(g.command, m, g.marks, std::move(scene), habit)) return true;
    g.unmarked = true;
    if (const uint32_t n = ++g_no_recording; n == 1 || n % 1000 == 0)
        NXLOG_W(kTag, "pass main+0x%x: no command recording to mark (%u times), the game's picture is shown", g.pass, n);
    return false;
}

// Tells the log's count what became of this graph's scene as far as it can be known here. The render thread knows the rest (own::Shown).
void tell_shown(const Graph& g) {
    if (g.placed && g.theirs == Shown::Nothing) return;   // the Place mark has said so
    own::interrupted();
    own::shown(g.frame, g.theirs != Shown::Nothing ? g.theirs : g.unmarked ? Shown::NoRecording : g.none);
}

// The innermost graph is over, or it was given up. What was given up is not all recorded: nothing of it may be left out.
void drop(bool over) {
    Graph& g = t_graphs[--t_depth];
    struct Freed {                               // whatever happens on the way
        Graph& g;
        ~Freed() {
            own::scene_of_graph(t_depth ? &t_graphs[t_depth - 1].read : nullptr);
            g = {};
        }
    } const freed{g};
    if (g.marks) {
        if (over && t_looks[t_depth]->complete(g.next)) {
            own::graph_recorded(*g.marks);
        } else {
            own::refuse(*g.marks);
            if (g.theirs == Shown::Nothing) g.theirs = Shown::Changed;
        }
    }
    tell_shown(g);
    own_read::own_graph_over(g.graph);
}

// Every kind of pass, once, when it first runs in this session, and every reason why a graph is the game's: a walk through the game then gives the list of
// what is still missing.
void tell(const Plan& p) {
    static std::mutex mutex;
    static std::array<uint64_t, 2> seen = {};
    static std::array<uint32_t, 32> unknown = {};
    std::lock_guard<std::mutex> lk(mutex);
    std::string names;
    for (size_t i = 0; i < std::size(own_graph::kPassNames); ++i) {
        if (!(p.seen[i / 64] & ~seen[i / 64] & uint64_t{1} << i % 64)) continue;
        if (!names.empty()) names += ", ";
        names += own_graph::kPassNames[i].name;
    }
    for (size_t i = 0; i < seen.size(); ++i) seen[i] |= p.seen[i];
    if (!names.empty()) NXLOG_I(kTag, "passes of the game that run for the first time: %s", names.c_str());
    for (const uint32_t pass : p.unknown) {
        if (!pass) break;
        const auto at = std::find_if(unknown.begin(), unknown.end(), [&](uint32_t u) { return !u || u == pass; });
        if (at == unknown.end() || *at) continue;
        *at = pass;
        NXLOG_W(kTag, "the game has a pass that is not known, main+0x%x: it always runs", pass);
    }
}

// Why a graph is the game's, or its scene is drawn: each reason once, and then now and then.
void tell(Plan::Why why, uint32_t pass, uint32_t views = 0) {
    using Why = Plan::Why;
    if (why == Why::NoScene || why == Why::Ours) return;
    static std::mutex mutex;
    struct Reason { Why why; uint32_t pass, times; };
    static std::array<Reason, 32> reasons = {};
    std::lock_guard<std::mutex> lk(mutex);
    const auto r = std::find_if(reasons.begin(), reasons.end(), [&](const Reason& x) { return !x.times || (x.why == why && x.pass == pass); });
    if (r == reasons.end()) return;
    if (!r->times) *r = {why, pass, 0};
    if (++r->times != 1 && r->times % 3000) return;
    const char* name = own_graph::pass_name(pass);
    switch (why) {
        case Why::NotReadable: NXLOG_W(kTag, "a render graph could not be read (%u times): it is the game's", r->times); break;
        case Why::Views: NXLOG_W(kTag, "more than one view of a 3D scene in a frame (%u graphs, %u views in this one): they are the game's", r->times, views); break;
        case Why::Used: NXLOG_W(kTag, "%s (main+0x%x) uses what the game's scene makes (%u graphs): the scene is drawn too", name, pass, r->times); break;
        case Why::NotFollowed: NXLOG_W(kTag, "what %s (main+0x%x) uses could not be read (%u graphs): it is the game's", name, pass, r->times); break;
        case Why::UsesNothing: NXLOG_W(kTag, "%s (main+0x%x) makes the scene and seems to use nothing (%u graphs): the game's scene is drawn too", name, pass, r->times); break;
        case Why::AfterFinished: NXLOG_W(kTag, "%s (main+0x%x) works on the finished picture (%u graphs): it is the game's", name, pass, r->times); break;
        case Why::HiddenGround: NXLOG_W(kTag, "%s (main+0x%x) hides ground without a usable cover (%u graphs): it is the game's", name, pass, r->times); break;
        case Why::Changed: NXLOG_W(kTag, "a render graph changed while it ran, at %s (main+0x%x; %u graphs): it is the game's", name, pass, r->times); break;
        default: break;
    }
}

own_graph::LastScene g_last_scene;

// The graph is not what it was taken for. All of it is still to be submitted, so it can become the game's from its start.
void give_back(Graph& g, uint32_t pass, const Own& t) {
    if (g.told && pass == t.pass[Own::TaskSightMapRender]) own::forbid(*g.marks);   // before anything that can fail
    if ((g.hidden || pass == t.pass[Own::TaskSightMapRender]) && own_read::covers_hidden_ground.load(std::memory_order_acquire))
        own_read::sight::unavailable(own_read::sight::battle(true), own_read::sight::Result::Graph, false);
    tell(Plan::Why::Changed, pass);
    g_changed.store(true, std::memory_order_relaxed);
    g_last_scene.given_back();
    g.sparse = false;
    if (g.told) {                                // too late: a part of its scene is in no recording. It gets our picture, if that shows nothing hidden
        return;
    }
    if (g.marks) own::refuse(*g.marks);
    g.theirs = Shown::Changed;
    g.ours = g.free = false;
}

// Something was thrown in one of the hooks, for want of memory. It must not get into the game's code, which knows nothing of it, and this graph is the game's.
// Where passes of its scene were left out already it goes on to get a picture of ours, as in give_back.
void give_up(Graph& g, const char* why) noexcept {
    static std::atomic<uint32_t> times{0};
    if (const uint32_t n = ++times; n == 1 || n % 1000 == 0) own::say_quietly([&] { NXLOG_W(kTag, "a render graph could not be followed (%u times): %s. It is the game's", n, why); });
    g.sparse = false;
    if (g.told) {
        if (g.pass && g.pass == own_graph::code(Own::TaskSightMapRender)) own::forbid(*g.marks);
        return;
    }
    if (g.marks) own::refuse(*g.marks);
    g_last_scene.given_back();                   // also where nobody knows yet what it was
    g.theirs = Shown::Changed;
    g.ours = g.free = g.held = false;
}
// Runs a hook's own code. failed: what to do with an exception.
template<class Body, class Failed> void contained(Body body, Failed failed) noexcept {
    try {
        body();
    } catch (const std::exception& e) {
        failed(e.what());
    } catch (...) {
        failed("unknown");
    }
}

Shown theirs(const Plan& p, bool only_one) {
    switch (p.picture) {
        case Plan::Why::NoScene: return p.views ? Shown::NoPlace : Shown::No3D;
        case Plan::Why::NotReadable: case Plan::Why::NotFollowed: return Shown::Unreadable;
        case Plan::Why::Views: return Shown::Views;
        case Plan::Why::AfterFinished: return only_one ? Shown::AfterFinished : Shown::Views;
        case Plan::Why::HiddenGround: return only_one ? Shown::HiddenGround : Shown::Views;
        default: return only_one ? Shown::Nothing : Shown::Views;
    }
}

void enter_graph(::Ctx* c) {
    if (own::reading_mode() != own::ReadingMode::Off) own::finish_readings(false);   // another picture of the same frame: its readers use what those of the one before kept
    // A graph that was left without its return (an exception, a long jump): its part of the stack is in use again.
    while (t_depth && t_graphs[t_depth - 1].stack <= sp(c)) drop(false);
    // Nested graphs are still followed so that the returns match. During a switch to
    // the game's view a battle can end and another take the same address unobserved.
    if (!t_depth && !own::wanted()) {
        own_read::sight::forget_battle();
        own::forget_open();
        own::interrupted();
        if (own::marking()) {
            std::unique_ptr<own_graph::Look>& look = t_looks[0];
            if (!look) look = std::make_unique<own_graph::Look>();
            Plan plan;
            if (own_read::guarded([&] { plan = own_graph::plan(c->x[0], *look); }) && (plan.views || plan.picture != Plan::Why::NotReadable))
                own::shown(own::frame_number(), plan.held ? Shown::Held : plan.views ? Shown::NotRead : Shown::No3D);
        }
        return;
    }
    if (t_depth == kDepth) {
        while (t_depth) drop(false);
        return;
    }
    Graph& g = t_graphs[t_depth++];              // before anything that can fail: its return comes in any case
    g.stack = sp(c);
    g.graph = c->x[0];
    g.frame = own::frame_number();
    own::scene_of_graph(&g.read);
    std::unique_ptr<own_graph::Look>& look = t_looks[t_depth - 1];
    if (!look) look = std::make_unique<own_graph::Look>();
    Plan plan, read;
    if (own_read::guarded([&] { read = own_graph::plan(c->x[0], *look); })) plan = read;
    if (plan.hidden && plan.views == 1) {
        const auto covers = own_read::covers_hidden_ground.load(std::memory_order_acquire);
        if (covers && covers(plan.hidden)) plan.covered();
    }
    // A refusal outlives this node. A later menu hold or a view without a cover must not
    // take the game's commands away before the depth reader finds out about the refusal.
    if (!plan.hidden && own_read::covers_hidden_ground.load(std::memory_order_acquire)) {
        const auto state = own_read::sight::battle(false);
        if (state && state->refused.load() && (plan.held || plan.replaces())) plan.keep_hidden();
    }
    tell(plan);
    bool only_one = true;
    if (plan.views) {
        static std::mutex mutex;
        static own_graph::ViewsPerFrame views;
        static std::weak_ptr<own::GraphFrame> last;   // the last graph with our picture
        std::lock_guard<std::mutex> lk(mutex);
        only_one = views.only_one(own::frame_number(), plan.views);
        if (plan.replaces() && only_one) last = g.marks = own::new_graph_frame();
        else if (const auto m = last.lock(); m && !only_one) own::refuse(*m);   // of this frame, or replayed long ago
    }
    // The view gate already returns split frames and the following grace period to
    // the game. A previous split says nothing about the rest of a scouting battle.
    if (plan.several_covers && plan.views == 1 && own_read::covers_hidden_ground.load(std::memory_order_acquire))
        own_read::sight::unavailable(own_read::sight::battle(true), own_read::sight::Result::Duplicate, false);
    plan.reasons(only_one, own::only(), [&](Plan::Why why, uint32_t pass) { tell(why, pass, plan.views); });
    g_last_scene.ran(plan, plan.replaces() && only_one);
    g.held = g_last_scene.holds(plan);
    static std::atomic<bool> held{false};
    static std::atomic<uint32_t> changes{0};
    if (held.exchange(plan.held, std::memory_order_relaxed) != plan.held && changes.fetch_add(1, std::memory_order_relaxed) < 500)
        NXLOG_I(kTag, "%s", plan.held ? "a menu holds the picture: the game draws no 3D scene" : "the held picture is over");
    g.ours = (plan.replaces() && only_one) || g.held;
    g.theirs = g.held ? Shown::Nothing : plan.held ? Shown::Held : theirs(plan, only_one);
    // Keep the scene available even if the GPU cannot draw the cover later.
    g.hidden = plan.hidden;
    g.free = !g.hidden && own::only() && g.ours && plan.leaves_out();
    static const bool may_skip = config_get_bool("gfx", "own_renderer_uncalled", false);
    if (may_skip) own_guard::install_for_game();
    static std::atomic<uint32_t> looks{0};
    // After a cut all of them are called until ours went in for what came after it: if ours fails then, there is the game's picture, and later our last one fits.
    static own_graph::Stretch stretch;
    uint32_t since = 0;
    if (may_skip && plan.views) {
        const own_read::ViewStart v = own_read::own_view_start(c->x[3], plan.depth + own_graph::kFirstInput);
        since = stretch.goes_on(v.view, v.anew, own::frame_number());
    }
    g.sparse = may_skip && g.free && !plan.may_cover && t_depth == 1 && looks.fetch_add(1, std::memory_order_relaxed) % kLookEvery && !g_changed.load(std::memory_order_relaxed) && own::scene_unneeded_since(since) && g_nothing.load(std::memory_order_relaxed);
}

void enter(::Ctx* c, uint64_t, void*) {
    contained([&] { enter_graph(c); }, [&](const char* why) {
        Graph* g = current();
        if (g && g->stack == sp(c) && g->graph == c->x[0]) return give_up(*g, why);
        contained([] { while (t_depth) drop(false); }, [](const char*) {});   // it never got a place of its own: no return may be taken for another graph's
    });
}

// A pass that draws markers into the scene: its kind of mark. Finished: it is none.
own::Mark markers(const Graph& g, Addr node, const Own& t) {
    using own::Mark;
    if (g.finished || (g.pass != t.pass[Own::Task3DUI] && g.pass != t.pass[Own::TaskPrimitive]) || !t_looks[t_depth - 1]->in_scene(g.next)) return Mark::Finished;
    if (g.pass == t.pass[Own::Task3DUI]) return Mark::Marks;
    int32_t group = -1;
    own_read::guarded([&] { group = own_graph::shapes_group(node, t); });
    return group < 0 ? Mark::Finished : group < own_graph::kFirstOver ? Mark::Marks : Mark::MarksOver;
}

// The game's scene is left out, and with it the depth that this pass tests against. What it draws would be wrong, so the log says when there is something.
void look_at_map_people(Addr node, const Own& t) {
    static std::atomic<uint32_t> looks{0}, said{0};
    if (looks.fetch_add(1, std::memory_order_relaxed) % kLookEvery || said.load(std::memory_order_relaxed) >= 5) return;
    int32_t n = -1;
    own_read::guarded([&] { n = own_graph::map_people(node, t); });
    if (n && said.fetch_add(1, std::memory_order_relaxed) < 5)
        NXLOG_W(kTag, "the game's mask of people gets %d more things in this battle (-1: not readable), without the depth of its scene", n);
}

// Before anything is left out: the render thread has to know that the graph has no whole scene.
bool tell_uncalled(Graph& g) {
    if (!g.told) g.told = mark(g, own::Mark::NotCalled);
    return g.told;
}

// The render thread found something in a pass of this kind that is not only settings and draws (own::PassHabit).
bool does_more(const Graph& g, size_t kind) {
    if (!g_habits[kind].more.load(std::memory_order_relaxed)) return false;
    static std::array<std::atomic<bool>, std::size(own_graph::kPassKinds)> said{};
    if (!said[kind].exchange(true, std::memory_order_relaxed)) NXLOG_W(kTag, "pass main+0x%x does more than draw, which its code did not tell us: it runs whole", g.pass);
    return true;
}

// Puts a function that does nothing in the place of a pass of the scene. The graph uses no result of the call.
bool leave_uncalled(::Ctx* c, Graph& g, size_t kind) {
    if (!g.sparse || own_graph::kPassKinds[kind].kind != Kind::Draws || does_more(g, kind) || !tell_uncalled(g)) return false;
    c->x[8] = g_nothing.load(std::memory_order_relaxed);
    static std::atomic<uint32_t> n{0};
    if (const uint32_t k = ++n; k == 1 || k % 10000 == 0) NXLOG_I(kTag, "%u passes of the game's scene were not called", k);
    return true;
}

void before_pass(::Ctx* c, Graph* g) {
    g->pass = own_graph::offset(c->x[8]);
    g->ran = true;
    if (!g->ours) return;
    const Own& t = own_addresses();
    const Addr context = c->x[1], node = c->x[0];
    bool same = false;
    own_read::guarded([&] { same = t_looks[t_depth - 1]->same(g->next, node, g->pass, t); });
    if (!same) {
        give_back(*g, g->pass, t);
        if (!g->ours) return;
    }
    Addr list = 0;
    uint32_t body = 0;
    own_read::guarded([&] {
        own_read::Reader r;
        const Addr at = r.ptr(context, 0);
        if (r.ok) list = at;
    });
    g->command = list ? list + 8 : 0;
    if (g->free) {
        const size_t i = own_graph::kind_index(g->pass, [&] {
            own_read::guarded([&] { body = own_graph::closure_body(node, g->pass); });
            return body ? body : 1;
        }, t);
        const Kind kind = i < std::size(own_graph::kPassKinds) ? own_graph::kPassKinds[i].kind : Kind::Other;
        if (g->pass == t.pass[Own::TaskObjectRender]) look_at_map_people(node, t);
        if (g->pass == t.pass[Own::TaskDepth] && g->sparse) g->short_depth = !does_more(*g, i) && tell_uncalled(*g);   // not between the pass's own marks
        if ((kind == Kind::Scene || kind == Kind::Draws) && !leave_uncalled(c, *g, i)) g->begun = mark(*g, own::Mark::SceneBegin, nullptr, &g_habits[i]);
    }
    if (g->pass == t.pass[Own::Task3DFinal] || g->pass == t.pass[Own::TaskSharpness]) mark(*g, own::Mark::Finishing);
    if (const own::Mark m = markers(*g, node, t); m != own::Mark::Finished) g->marking = mark(*g, m);
    if ((g->pass != t.pass[Own::SetupCapturePass] && g->pass != t.pass[Own::Task2DFinal]) || !g->finished || g->placed) return;
    if (g->held) {                               // ours stays up as well
        auto last = std::make_shared<own::FrameScene>();
        last->held = true;
        g->scene = std::move(last);
    }
    if (!g->scene && g->reading) g->scene = std::shared_ptr<const own::FrameScene>(g->reading, &g->reading->scene);
    if (!g->scene) {
        g->none = own::why_none(&g->read);
        g->scene = own::collect();
    }
    // A hidden view always recorded the whole game scene. Commit before replay
    // can pick up the Place mark, or keep that recording for this graph.
    if (g->hidden && !own_read::sight::place(g->hidden, g->scene.get(), own_read::sight::current_battle())) {
        g_last_scene.given_back();
        if (g->marks) own::refuse(*g->marks);
        g->theirs = Shown::Changed;
        g->ours = false;
        return;
    }
    if (g->free && !g->scene && g->none != Shown::NotRead) {   // the render thread says what was shown, so it has to know why there is none
        auto why = std::make_shared<own::FrameScene>();
        (g->none == Shown::Empty ? why->empty : why->unsure) = true;
        g->scene = std::move(why);
    }
    if (g->scene || g->free) g->placed = mark(*g, own::Mark::Place, g->scene);   // a scene that was left out gets a picture in any case
}

void after_pass(Graph* g) {
    if (g->begun) mark(*g, own::Mark::SceneEnd);
    g->begun = false;
    if (g->marking) mark(*g, own::Mark::MarksEnd);
    g->marking = false;
    if (g->ours && !g->ran && t_looks[t_depth - 1]->runs(g->next)) give_back(*g, 0, own_addresses());
    g->ran = false;
    ++g->next;
    if (g->ours) {
        if (g->pass == own_graph::code(Own::TaskDepth) && g->marks && !g->reading && own::world_waiting()) own::scene_read(*g->marks);
        g->finishing |= g->pass == own_graph::code(Own::Task3DFinal) || g->pass == own_graph::code(Own::TaskSharpness);
        if (g->finishing) g->finished = mark(*g, own::Mark::Finished) || g->finished;
        g->finishing = false;                    // it stays where that threw, and the mark comes after the next pass
    }
    g->pass = 0;
}

void before(::Ctx* c, uint64_t, void*) {
    if (Graph* g = current()) contained([&] { before_pass(c, g); }, [&](const char* why) { give_up(*g, why); });
}

void after(::Ctx*, uint64_t, void*) {
    Graph* g = current();
    if (!g) return;
    const size_t next = g->next + 1;
    contained([&] { after_pass(g); }, [&](const char* why) {
        give_up(*g, why);
        g->begun = g->marking = g->ran = false;
        g->next = next;                          // as after any pass
        g->pass = 0;
    });
}

void leave(::Ctx*, uint64_t, void*) {
    if (t_depth) contained([] { drop(true); }, [](const char*) {});
}
}  // namespace

// Only the dispatcher knows whether this thread is inside a graph with a cover.
bool own_read::own_graph_may_hide_ground() {
    const auto* g = current();
    return g && g->hidden;
}

bool own_read::own_graph_is_ours() {
    const Graph* g = current();
    // A scouting view must be checked here before Place, while a worker's scene is private until the render thread waits.
    return g && g->ours && !g->hidden && g->marks && !g->reading && !g->read.world;
}

void own_read::own_graph_read(const std::function<std::shared_ptr<own::Reading>()>& apart, const std::function<void()>& here) {
    Graph* g = current();
    if (own_graph_is_ours()) {
        if (auto reading = apart()) {
            g->reading = std::move(reading);
            own::scene_promised(*g->marks, g->reading);
            return;
        }
        own::reading_not_given();
    } else if (g && g->reading) {
        own::finish_readings(false);
        own::scene_promised(*g->marks, nullptr);
        g->read = std::move(g->reading->scene);    // nothing was published for this graph since it went there
        g->reading = nullptr;
    }
    here();
}

bool own_read::own_graph_leaves_depth() {
    const Graph* g = current();
    return g && g->sparse && g->short_depth && g->begun && g->pass == own_graph::code(Own::TaskDepth);
}

own::FrameScene own_read::own_graph_scene() {
    const Graph* g = current();
    return g ? g->read : own::FrameScene();
}

// The one function that runs a graph's passes: its entry, before a pass's code (x8; x0 its node, x1 the render context) is called, after it (also
// reached for a pass that is not run), its return. The game fills the graph's table right before it, on the same thread, and what is added later would
// never be opened. Whether a pass can still switch another one off or give it something else cannot be seen from there, so before_pass compares.
bool own_read::own_passes_install(const Registrations& hooks) {
    // Without the game's people in it, it has to say that nobody is there, not where they were when it was made last.
    g_habits[own_graph::kind_index(own_graph::code(Own::TaskCharaMask), [] { return 1u; })].blank = true;
    const Own& t = own_addresses();
    const std::pair<Addr, InlineHookFn> kSites[] = {{kMain + t.kEnter, enter}, {kMain + t.kBefore, before},
                                                    {kMain + t.kAfter, after}, {kMain + t.kLeave, leave}};
    for (size_t i = 0; i < g_hooks.size(); ++i) {
        g_hooks[i] = hooks.add_inline(kSites[i].first, kSites[i].second, nullptr);
        if (g_hooks[i]) continue;
        NXLOG_W(kTag, "build %s: cannot register graph inline hook at main+%x", g_build.build_id, unsigned(kSites[i].first - kMain));
        own_passes_remove();
        return false;
    }
    g_nothing = hle_register("own_renderer_pass_not_called", [](::Ctx*) {});
    return true;
}

void own_read::own_passes_remove() {
    for (uint32_t& id : g_hooks) {
        if (id) hook_remove(id);
        id = 0;
    }
}

}  // namespace nxrt::games::ObeliskChamber
