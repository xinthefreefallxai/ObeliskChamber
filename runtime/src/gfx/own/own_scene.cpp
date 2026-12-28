// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's switch, its view and the hand-over of scenes from the game's threads to the renderer (nxrt/own_scene.h).
#include "nxrt/own_color.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_scene.h"

#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/mod_notice.h"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";
std::mutex g_mu;
FrameScene g_latest;
thread_local FrameScene* t_graph = nullptr;   // a guest thread is one host thread for as long as it lives (kernel/thread.cpp)
// The scene the calling thread works on.
struct Current {
    std::unique_lock<std::mutex> lk = t_graph ? std::unique_lock<std::mutex>() : std::unique_lock<std::mutex>(g_mu);
    FrameScene& scene = t_graph ? *t_graph : g_latest;
};
// The marks of a view that no picture of ours has followed yet. Those of a view that is not known count for every view; a scene whose view is not
// known has no others.
struct Waiting {
    struct Said {
        uint64_t first = 0, last = 0;    // the orders of the scenes that said it. 0: none. A picture of one in between has it and leaves it for the later ones
        void add(uint64_t from, uint64_t to) {
            if (!from) return;
            first = first ? std::min(first, from) : from;
            last = std::max(last, to);
        }
        bool by(uint64_t order) const { return first && first <= order; }
        void drawn(uint64_t order) {
            if (!by(order)) return;
            if (last <= order) *this = {};
            else first = order + 1;
        }
    };
    uint64_t view = 0;
    Said cut, anew;
    bool of(const FrameScene& s) const { return !view || view == s.world->view_id; }
    uint64_t last() const { return std::max(cut.last, anew.last); }
};
std::mutex g_waiting_mu;
std::vector<Waiting> g_waiting;
uint64_t g_order = 0;                    // under it too
constexpr size_t kWaiting = 64;          // views (guess: more than a frame has). Some are never drawn

Waiting& waiting_of(uint64_t view) {     // under the lock
    const auto w = std::ranges::find(g_waiting, view, &Waiting::view);
    return w != g_waiting.end() ? *w : g_waiting.emplace_back(Waiting{view, {}, {}});
}

uint64_t note(const Scene& s) {
    std::lock_guard<std::mutex> lk(g_waiting_mu);
    const uint64_t order = ++g_order;
    if (!s.any()) return order;
    Waiting& w = waiting_of(s.view_id);
    if (s.cut) w.cut.add(order, order);
    if (s.anew) w.anew.add(order, order);
    if (g_waiting.size() > kWaiting) {   // the one that waits longest gives up its name, not its marks: one picture too many starts anew
        const auto longest = std::ranges::min_element(g_waiting, {}, [](const Waiting& a) { return a.view ? a.last() : UINT64_MAX; });
        const Waiting old = *longest;
        g_waiting.erase(longest);
        Waiting& any = waiting_of(0);
        any.cut.add(old.cut.first, old.cut.last);
        any.anew.add(old.anew.first, old.anew.last);
    }
    return order;
}
std::string g_parts = "all";             // written before the game starts
constexpr std::string_view kPartNames[] = {"world", "characters", "lighting", "effects", "particles", "surfaces", "smooth", "capsules", "crowd", "cover"};
bool g_only = false;                     // the same
std::atomic<bool> g_glow_as_drawn{false};
std::atomic<StartProblem> g_problem{StartProblem::None};
std::atomic<uint32_t> g_parts_failed{0}; // a bit for each of kPartNames
constexpr const char* kViewNames[] = {"game", "split", "own"};
std::mutex g_view_mutex;                 // for those who change it
int g_chosen = -1;                       // our renderer could not start: the view that was chosen
}  // namespace

namespace detail {
std::atomic<int> g_view{-1};
ReadingMode g_reading_mode = ReadingMode::Off;
bool g_draw_step_log = false;
}

static uint32_t part_bit(std::string_view name) {
    for (uint32_t i = 0; i < std::size(kPartNames); ++i)
        if (kPartNames[i] == name) return 1u << i;
    return 0;
}

void part_failed(std::string_view name) { g_parts_failed.fetch_or(part_bit(name), std::memory_order_relaxed); }

uint32_t failed_parts() { return g_parts_failed.load(std::memory_order_relaxed); }
void set_failed_parts(uint32_t bits) { g_parts_failed.store(bits, std::memory_order_relaxed); }

bool part_unavailable(std::string_view name) { return (g_parts_failed.load(std::memory_order_relaxed) & part_bit(name)) != 0; }

bool part_enabled(std::string_view name) {
    if (part_unavailable(name)) return false;
    if (name == "cover" && !part_enabled("surfaces")) return false;  // the cover reads the people mask
    std::string_view rest = g_parts;
    while (!rest.empty()) {
        const size_t end = std::min(rest.find(','), rest.size());
        std::string_view word = rest.substr(0, end);
        rest.remove_prefix(std::min(end + 1, rest.size()));
        while (!word.empty() && word.front() == ' ') word.remove_prefix(1);
        while (!word.empty() && word.back() == ' ') word.remove_suffix(1);
        if (word == name || word == "all") return true;
    }
    return false;
}

bool only() { return g_only; }
bool glow_as_drawn() { return g_glow_as_drawn.load(std::memory_order_relaxed); }
void set_glow_as_drawn(bool on) {
    if (g_glow_as_drawn.exchange(on, std::memory_order_relaxed) != on) NXLOG_I(kTag, "glows are as wide as %s", on ? "the picture has points for" : "on the console");
}

bool configured_glow_as_drawn() {
    std::string glow = config_get_str("gfx", "own_glow_width", "console");
    for (char& c : glow) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (glow != "console" && glow != "picture") NXLOG_W(kTag, "unknown [gfx] own_glow_width '%s': using console", glow.c_str());
    return glow == "picture";
}

void disable() {
    {
        const std::lock_guard<std::mutex> lk(g_view_mutex);
        detail::g_view.store(-1, std::memory_order_relaxed);
        g_chosen = -1;
    }
    g_only = false;
    g_problem = StartProblem::None;
    g_glow_as_drawn.store(false, std::memory_order_relaxed);
    if (reading_mode() != ReadingMode::Off) stop_readings();   // the game calls this once, before it starts. A test that changes the mode leaves nobody reading
    detail::g_reading_mode = ReadingMode::Off;
    detail::g_draw_step_log = false;
}

bool prepare_configuration() {
    disable();
    if (!config_get_bool("gfx", "own_renderer", false)) return false;
    g_parts_failed.store(0, std::memory_order_relaxed);
    g_parts = config_get_str("gfx", "own_renderer_parts", "all");
    return true;
}

void configure() {
    if (prepare_configuration()) activate_configuration();
}

void activate_configuration() {
    const std::lock_guard<std::mutex> lk(g_view_mutex);
    const std::string name = config_get_str("gfx", "own_renderer_view", "own");
    int v = -1;
    for (int i = 0; i < 3; ++i)
        if (name == kViewNames[i]) v = i;
    if (v < 0) {
        NXLOG_W(kTag, "unknown [gfx] own_renderer_view '%s': using own", name.c_str());
        v = static_cast<int>(View::Own);
    }
    g_only = config_get_bool("gfx", "own_renderer_only", true);
    set_glow_as_drawn(configured_glow_as_drawn());
    // A snapshot of the game's memory is taken by the game's thread, in the middle of its reading.
    if (config_get_str("gfx", "own_snapshot", "").empty())
        detail::g_reading_mode = config_get_bool("gfx", "own_reading_check", false)    ? ReadingMode::Check
                                 : config_get_bool("gfx", "own_reading_thread", true)  ? ReadingMode::Thread
                                                                                       : ReadingMode::Off;
    detail::g_draw_step_log = config_get_bool("gfx", "own_draw_step_log", false);
    detail::g_view.store(v, std::memory_order_relaxed);
    const char* const reader = reading_mode() == ReadingMode::Thread ? "a thread of ours" : reading_mode() == ReadingMode::Check ? "the game's thread and once more by ours" : "the game's thread";
    NXLOG_I(kTag, "own renderer on, showing: %s, parts: %s%s, scenes read by %s", kViewNames[v], g_parts.c_str(), g_only ? ", the game's scene is not drawn under ours" : "", reader);
}

void set_view(View v) {
    const std::lock_guard<std::mutex> lk(g_view_mutex);
    if (!enabled()) return;
    if (g_chosen >= 0) {
        g_chosen = static_cast<int>(v);
        NXLOG_I(kTag, "showing: game, as our renderer could not start");
        return;
    }
    detail::g_view.store(static_cast<int>(v), std::memory_order_relaxed);
    NXLOG_I(kTag, "showing: %s", kViewNames[static_cast<int>(v)]);
}

namespace {
const char* explanation(StartProblem problem) {
    switch (problem) {
        case StartProblem::Version: return "Using Game. This game version or build has no {renderer} support.";
        case StartProblem::Hooks: {
            if (!emitted_hooks_supplied()) return "Using Game. This program has no record of {renderer} scene hooks. Run Set up again.";
            const auto reason = emitted_hooks_reason();
            if (reason == "wrong record size") return "Using Game. The {renderer} hook record has the wrong size. Run Set up again.";
            if (reason == "function changed") return "Using Game. Modified game code prevents verification of {renderer} scene hooks.";
            if (reason == "mod site conflict") return "Using Game. A mod conflicts with a {renderer} scene hook. Check the setup log, move that mod out temporarily and run Set up again.";
            return "Using Game. This build could not verify {renderer} scene hooks.";
        }
        case StartProblem::Device: return "Using Game. {renderer} could not start. Check the log for details.";
        case StartProblem::Feature: return "Using Game. This graphics card lacks a feature that {renderer} needs. The log names it.";
        case StartProblem::Shader: return "Using Game. The graphics driver refused a {renderer} shader. Update the driver. The log names it.";
        case StartProblem::Memory: return "Using Game. {renderer} ran out of memory and will retry.";
        case StartProblem::None: return nullptr;
    }
    return nullptr;
}

void report_problem(StartProblem problem) {
    if (g_problem.exchange(problem) == problem || problem == StartProblem::None) return;
    say_quietly([&] { modnotice::post(modnotice::kHostOwner, modnotice::kLevelWarning, explanation(problem)); });
}
}

const char* start_problem() { return explanation(g_problem.load()); }

bool installation_failed() {
    const auto problem = g_problem.load();
    return problem == StartProblem::Version || problem == StartProblem::Hooks;
}

bool refused_for_good() {
    const auto problem = g_problem.load();
    return problem != StartProblem::None && problem != StartProblem::Memory;
}

void report_start_problem(StartProblem problem) {
    const std::lock_guard<std::mutex> lk(g_view_mutex);
    if (installation_failed()) return;
    if (g_chosen < 0) report_problem(problem);
}

void cannot_start(bool cannot, StartProblem problem) {
    const std::lock_guard<std::mutex> lk(g_view_mutex);
    // Restarting the Vulkan back end cannot supply missing game hooks.
    if (installation_failed()) return;
    report_problem(cannot ? problem : StartProblem::None);
    if (!enabled() || cannot == (g_chosen >= 0)) return;
    if (cannot) {
        g_chosen = detail::g_view.exchange(static_cast<int>(View::Game), std::memory_order_relaxed);
    } else {
        detail::g_view.store(g_chosen, std::memory_order_relaxed);
        g_chosen = -1;
    }
}

void cycle_view() {
    int now;
    {
        const std::lock_guard<std::mutex> lk(g_view_mutex);
        now = g_chosen >= 0 ? g_chosen : static_cast<int>(view());
    }
    set_view(static_cast<View>((now + 1) % 3));
}

FrameScene* scene_of_graph(FrameScene* scene) { return std::exchange(t_graph, scene); }

OpenView open_view(const Scene& scene, const Characters* people, const Effects* effects) {
    const Particles* particles = effects ? effects->particles.get() : nullptr;
    const Sky* sky = effects && !effects->sky.ramp.empty() ? &effects->sky : nullptr;
    const bool left_out = scene.unsupported + scene.invalid > scene.in_sun_lists || scene.clear_unsupported || scene.unread ||
                          (people && people->unsupported + people->invalid > people->in_shadow_lists) || (particles && particles->left_out) || (sky && sky->partly);
    const bool seen = (people && !people->meshes.empty()) || !scene.crowds.empty() || !scene.sheets.empty() || !scene.spots.empty() ||
                      (particles && (!particles->emitters.empty() || !particles->marks.empty())) || (sky && shows(*sky));
    if (!seen && !left_out && !(effects && effects->sky.unread)) return OpenView::Empty;
    return !sky ? OpenView::Unknown : left_out ? OpenView::Unsure : OpenView::Whole;
}

namespace {
// The view of the last scene that was read, if it was read in full once or had solid things since its last cut, and for how many scenes without a break not all
// of it was known.
struct {
    std::mutex mutex;
    uint64_t view = 0;                   // 0: ours does not go on
    uint32_t unsure = 0;
} g_going;
void stop_going(const SceneMarks& marks) {
    if (!marks.any()) return;
    std::lock_guard<std::mutex> lk(g_going.mutex);
    g_going.view = 0;
}
}  // namespace

void forget_open() {
    std::lock_guard<std::mutex> lk(g_going.mutex);
    g_going.view = 0;
}

void settle_open(Scene& scene, OpenView what) {
    stop_going(scene);
    std::lock_guard<std::mutex> lk(g_going.mutex);
    if (g_going.view != scene.view_id) g_going.view = 0;
    if (scene.things() || what == OpenView::Whole) g_going.view = scene.view_id;
    else if (what == OpenView::Empty) g_going.view = 0;
    scene.open = !scene.things() && (what == OpenView::Whole || (what == OpenView::Unsure && g_going.view));
    scene.lacking = scene.open && what != OpenView::Whole;
    if (!scene.lacking) {
        g_going.unsure = 0;
    } else if (!(t_graph && t_graph->again)) {
        if (const uint32_t n = ++g_going.unsure; n == 300 || n % 10000 == 0)
            NXLOG_W(kTag, "a view without solid things is ours although a part of it was not read, for %u pictures now: %u and %u rows of its lists, %u see-through (none: its people, effects, sky or light)", n,
                    scene.unsupported + scene.invalid - scene.in_sun_lists, scene.unread, scene.clear_unsupported);
    }
}

void publish(std::shared_ptr<const Scene> scene, std::shared_ptr<const Characters> characters,
             std::shared_ptr<const Light> light, std::shared_ptr<const Effects> effects) {
    if (!scene) return;
    const uint64_t order = t_graph && t_graph->again ? 0 : note(*scene);
    const Current now;
    FrameScene& latest = now.scene;
    if (!scene->shows()) {
        if (latest.world) return;
        const bool nothing = open_view(*scene, characters.get(), effects.get()) == OpenView::Empty;
        latest.empty |= nothing && !latest.unsure;
        latest.unsure |= !nothing;
        if (latest.unsure) latest.empty = false;
        return;
    }
    const auto fuller = [](const Scene& a, const Scene& b) { return a.things() != b.things() ? a.things() > b.things() : a.open && !b.open; };
    if (!latest.world || fuller(*scene, *latest.world)) {
        latest.world = std::move(scene);
        latest.characters = std::move(characters);
        latest.light = std::move(light);
        latest.effects = std::move(effects);
        latest.order = order;
        latest.lost = nullptr;
        latest.empty = latest.unsure = false;
    }
}

void publish_lost(std::shared_ptr<const Scene> marks) {
    if (!marks) return;
    stop_going(*marks);
    const uint64_t order = t_graph && t_graph->again ? 0 : note(*marks);
    const Current now;
    if (now.scene.world) return;
    now.scene.lost = std::move(marks);
    now.scene.order = order;
}

std::shared_ptr<const FrameScene> collect() {
    FrameScene f;
    {
        const Current now;
        f = std::exchange(now.scene, {});
    }
    return f.world || f.lost ? std::make_shared<const FrameScene>(std::move(f)) : nullptr;
}

void forget_world() {
    Current().scene = {};
}

SceneMarks marks_waiting(const FrameScene& scene) {
    SceneMarks m;
    std::lock_guard<std::mutex> lk(g_waiting_mu);
    for (const Waiting& w : g_waiting) {
        if (!w.of(scene)) continue;
        m.cut |= w.cut.by(scene.order);
        m.anew |= w.anew.by(scene.order);
    }
    return m;
}

void marks_drawn(const FrameScene& scene) {
    std::lock_guard<std::mutex> lk(g_waiting_mu);
    for (Waiting& w : g_waiting) {
        if (!w.of(scene)) continue;
        w.cut.drawn(scene.order);
        w.anew.drawn(scene.order);
    }
    std::erase_if(g_waiting, [](const Waiting& w) { return !w.last(); });
}

bool world_waiting() {
    return Current().scene.world != nullptr;
}

}  // namespace nxrt::own
