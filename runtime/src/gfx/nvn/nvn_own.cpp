// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: our picture of the scene goes into the image that holds the game's finished 3D picture, right before the game draws its
// menus on that image (nxrt/own_takeover.h). The menus, the fades and everything after them then work on ours as they do on the game's.
#include "nvn_own.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iterator>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>

#include "api_dlss.h"
#include "extras/framegen.h"
#include "nvn_cmdq.h"
#include "nvn_framegen.h"
#include "nvn_graph_recording.h"
#include "nvn_pipeline.h"
#include "nxrt/config.h"
#include "nxrt/cpu_limit.h"
#include "nxrt/extras.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/log.h"
#include "nxrt/mod_notice.h"
#include "nxrt/own_reading.h"
#include "own/own_card.h"
#include "own/own_mark.h"
#include "own/own_marks.h"
#include "own/own_orders.h"
#include "own/own_pipelines.h"
#include "own/own_place.h"
#include "own/own_renderer.h"
#include "own/own_sight_history.h"

namespace nxrt::own {
namespace {
std::atomic<uint32_t> g_asked{1};            // the game's presents
// The present at which the render thread last left a scene out and drew ours for it, and below it the frame in which that graph began. One value, so that nobody
// sees the one without the other. 0: something went wrong since. An old one says nothing: there was a film or a menu in between.
std::atomic<uint64_t> g_settled{0};
std::atomic<uint32_t> g_size_since{0};      // a queued success from before a rebuild cannot give the all clear
constexpr uint32_t kSettledFor = 4;
std::atomic<uint32_t> g_breaks{0};           // calls of interrupted()
}  // namespace

void size_changes() { g_size_since.store(frame_number() + 1); }
static bool after_resize(uint32_t frame) {
    const uint32_t since = g_size_since.load();
    return !since || static_cast<int32_t>(frame - since) >= 0;
}
static bool still_settled(uint64_t s) {
    return s && after_resize(static_cast<uint32_t>(s)) && g_asked.load(std::memory_order_relaxed) - static_cast<uint32_t>(s >> 32) <= kSettledFor && only() && view() == View::Own;
}
bool scene_unneeded() { return still_settled(g_settled.load(std::memory_order_relaxed)); }
bool scene_unneeded_since(uint32_t frame) {
    const uint64_t s = g_settled.load(std::memory_order_relaxed);
    return still_settled(s) && static_cast<int32_t>(static_cast<uint32_t>(s) - frame) >= 0;
}
void interrupted() {
    g_breaks.fetch_add(1);
    g_settled.store(0);
}
uint32_t frame_number() { return g_asked.load(std::memory_order_relaxed); }
void frame_asked() { count_shown(g_asked.fetch_add(1, std::memory_order_relaxed)); }

std::shared_ptr<GraphFrame> new_graph_frame() {
    auto g = std::make_shared<GraphFrame>();
    g->frame = frame_number();
    g->breaks = g_breaks.load();
    return g;
}
void scene_read(GraphFrame& graph) { graph.read.store(true, std::memory_order_release); }
void scene_promised(GraphFrame& graph, std::shared_ptr<Reading> reading) { graph.reading = std::move(reading); }
void graph_recorded(GraphFrame& graph, uint32_t cover_frames) {
    graph.cover_frames = cover_frames;
    graph.closed.store(true, std::memory_order_release);
}
void forbid(GraphFrame& graph) { graph.forbidden.store(true, std::memory_order_release); }
void refuse(GraphFrame& graph) { graph.refused.store(true, std::memory_order_release); }

bool put_mark(uint64_t command, Mark mark, const std::shared_ptr<GraphFrame>& graph, std::shared_ptr<const FrameScene> scene, PassHabit* habit) {
    using namespace nvn::be;
    CommandBuffer* cb = graph_recording::current<CommandBuffer>(command);
    if (!cb || !graph) return false;
    Ref<OwnMark> m(new OwnMark());
    m->mark = mark;
    m->graph = graph;
    m->scene = std::move(scene);
    m->habit = habit;
    std::lock_guard<CmdLock> lk(cb->lock);
    if (!cb->recording || !cb->rec) return false;
    CmdList& list = *cb->rec;
    m->list = &list;
    if (mark == Mark::SceneBegin || mark == Mark::Finishing) {
        graph->pass_list = &list;
        graph->pass_at = list.bytes.size();
        if (mark == Mark::Finishing) return true;
    }
    if (mark == Mark::Finished) {
        if (graph->pass_list == &list && graph->pass_at < list.bytes.size()) {
            RecordReader r(list);
            r.rewind_to(list.bytes.data() + graph->pass_at);
            while (r.next()) {
                if (r.op() != Op::SetRenderTargets) continue;
                const TargetRef& t = r.payload<P_RenderTargets>().color[0];
                graph->goal = Ref<Texture>::share(r.payload<P_RenderTargets>().count ? t.tex : nullptr);
                graph->goal_view = t.view;
                graph->goal_has_view = t.has_view != 0;
            }
        }
    }
    // First the mark, then what is said of it: without memory for it the graph must not promise a mark that is not there.
    list.hold(m.get());
    {
        struct Meter {                           // not a command of the game's: it takes none of its command memory
            CmdList& list;
            bool there = false;
            CommandBuffer* const meter = std::exchange(list.meter, nullptr);
            ~Meter() {
                list.meter = meter;
                if (!there) list.held.pop_back();
            }
        } without{list};
        list.emit(Op::OwnMark, P_OwnMark{m.get()});
        without.there = true;
    }
    if (mark == Mark::Finished) graph->finished.store(&list, std::memory_order_release);
    if (mark == Mark::Place) {
        if (!graph->reading && m->scene && m->scene->world && m->scene->world->shows()) {   // one that is still being read: own_settle
            graph->width = m->scene->world->width;
            graph->height = m->scene->world->height;
            graph->scene = m->scene;
        }
        graph->place.store(&list, std::memory_order_release);
        shown(graph->frame, Shown::Marked);
    }
    if (mark == Mark::NotCalled) graph->uncalled.store(true, std::memory_order_release);
    return true;
}

}  // namespace nxrt::own

namespace nxrt::nvn::be::gpu {
bool own_no_slot_for_test = false;
static uint64_t g_things_left_out = 0;
namespace {
constexpr const char* kTag = "own";
own::Renderer g_own;
std::atomic<bool> g_discarded{false};
own::Place g_place;
own::Marks g_marks;
enum class Start : uint8_t { Not, Runs, Ready, Failed, Short };   // Short: there was no memory for the pipelines, it is tried again
struct Starter {                            // the start of the three above. While it runs nobody but its thread uses them
    std::atomic<Start> state{Start::Not};
    std::mutex mutex;                       // of what follows
    std::thread thread;
    bool stopped = false;                   // the back end goes down
    bool waits = false;                     // [gfx] own_pipelines_wait
    std::chrono::steady_clock::time_point asked;
    uint32_t shorts = 0;
    uint64_t again = 0;                     // render thread: the present from which on it is tried again
};
Starter& g_start = *new Starter;            // never destroyed: a thread that still runs in a static destructor would end the process
struct {                                    // scenes in a row that kept the game's picture, or our last one, because ours was not ready
    uint32_t scenes = 0;
    uint32_t again = 0, black = 0;          // of them: with our last picture, and with none
    double stood = 0;                       // how long our last picture was up in all, seconds
    bool standing = false;                  // it was at the last one
    std::chrono::steady_clock::time_point since, last;
    uint32_t made = 0;                      // of order_counts
    bool denied = false;                    // one of them needs a pipeline that the driver refused
} g_late;
bool g_told[3] = {}, g_logged[3] = {};      // of enum Trouble: that a scene lacks a refused shader, that it lacks memory, that our picture could not be put up
// After ours came back once, the next pipeline that is missing can take it away again. So that the picture does not go to and fro, ours has to be whole for longer
// each time before it is shown again. The same where a scene needs one that the driver refused.
struct Steady {
    static constexpr uint32_t kLeast = 30, kMost = 120;   // whole pictures in a row: a guess
    static constexpr uint64_t kSoon = 300;                // presents
    uint64_t back_at = ~0ull;               // when ours was shown again
    uint32_t need = 0, whole = 0;
} g_steady;
uint64_t g_present = ~0ull;                 // the presents counted when our picture was last tried
uint64_t g_ours_at = ~0ull, g_theirs_at = ~0ull;   // and when a scene last had our picture, and the game's
bool g_missing = false;                     // visible objects missing from the picture we just placed
bool g_whole = false;                       // ours was not a split view
uint64_t g_new_at = 0;                      // own_new_picture_at
struct { const Texture* texture; uint32_t level, layer; } g_ours_in = {};   // what our picture went into last. Only compared
uint64_t g_serial[own::kSlots] = {};        // the submission that last used a slot
uint32_t g_slot = 0;
bool g_ready = false;                       // the last try put our picture in: the next frame may count on it
// Our picture is made once per presented frame. A graph whose scene is left out has that turn from its first such pass on, until it has its picture.
const own::GraphFrame* g_debtor = nullptr;  // only compared
uint64_t g_debt_present = 0;                // the present it began in
uint32_t g_frames = 0;                      // with our picture
uint64_t g_drawn_at = ~0ull;                // and when ours was last drawn, not only shown again
uint64_t g_wait_until = 0;                  // after a failure the game's scene is drawn up to this present
// There was no memory for the two pictures that the game's markers need. The game's picture stays then, with them: without cells and health bars a battle cannot
// be played. It stays until no graph had markers for kPipelineRetry presents, so that it does not go to and fro with them, and as long passes between two tries.
struct {
    uint64_t tried = ~0ull;                 // the present of the last try. ~0: nothing failed
    uint64_t seen = 0;                      // the last present that had markers
} g_no_canvas;
// Pictures of ours in a row that were drawn and not shown because the graph's markers were in the game's (GraphFrame::left). The next graph has them in ours. Where that
// never comes, as with graphs that are always submitted before they are recorded to their end, ours is shown without them after so many, a second or less: a guess.
constexpr uint32_t kWaitsMost = 60;
uint32_t g_waited = 0;                      // since markers last went into ours
struct Point {                              // of the run of scenes
    bool any = false;
    uint32_t frame = 0, breaks = 0;         // of its GraphFrame
    bool camera_known = false;              // no: its scene was lost, and only its view is known
    float camera[16] = {};                  // view_projection
    uint64_t view = 0;                      // Scene::view_id. 0: not known
};
constexpr uint32_t kNoSet = ~0u;
// What our image holds, and all that is known about it. Written when a new picture was recorded into the image and into its target, and by lose.
struct Kept {
    VkImageView view = VK_NULL_HANDLE;      // null: nothing that may be shown again
    VkExtent2D extent = {};
    bool linear = false, wide = false;
    uint32_t set = kNoSet;                  // the slot whose set in g_place names it
    Point of;                               // the scene that it was drawn for
    bool marked = false;                    // markers of the game were drawn into it
    VkExtent2D scene = {};                  // before scaling to the attachment
    std::shared_ptr<const own::Sight> sight = {}; // only for a newly drawn cover awaiting presentation
} g_kept;
own::CoveredFrames g_covered;
Kept g_last;                                // the same picture for as long as the image holds it, however old and whatever was up since. It is better than black
Point g_seen;                               // the last one that had the turn at the place for our picture, drawn or not
struct Fit {                                // what our picture last went into
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    bool operator==(const Fit& o) const { return format == o.format && extent.width == o.extent.width && extent.height == o.extent.height; }
} g_fit;
struct {                                    // our scene while markers are drawn on it, until it is finished
    const own::GraphFrame* graph = nullptr; // only compared
    uint64_t present = 0;
    uint32_t slot = 0;
    const own::Between* scene = nullptr;    // null: it could not be drawn
    bool on = false, over = false;          // the exposure is on it, what is in the air is drawn
    Fit fit;
} g_open;
constexpr uint64_t kHeldAfter = 2;          // presents: a picture that is held comes right after the scene it is of
OwnSkipped g_skipped;
// presents, about a second: after a failure ours has to go well for so long beside the game's scene before that is left out again. What failed once may
// well fail again at once, or a part of ours is still being made, and until then there is a picture of this frame to show instead of an old one or black.
constexpr uint64_t kWaitPresents = 60;
constexpr uint32_t kNext = 2;               // frames: one that comes so soon after another goes on from it. One may be missing: a present without a graph
constexpr uint64_t kStandsAfter = 1;        // presents: one that stands in comes right after ours. With one between them something else can have been on the screen
constexpr uint32_t kStandsIn = 2;           // frames: for so many in a row, right after the one that it was drawn for, our last picture stands in for scenes that were lost
constexpr uint32_t kRecent = 4;             // and so far from it our last picture may stand in for one that is missing
constexpr uint64_t kPausePresents = 4;      // so many presents after our last picture nothing of it is used any more. A game slower than the screen has fewer

// Counted since the last log line.
struct Counts {
    uint32_t unproven = 0;                  // of not_drawn: after a failed submission
    uint32_t placed = 0, not_drawn = 0, no_target = 0, other_shape = 0, twice = 0;
    uint32_t without_theirs = 0, later = 0, shown_again = 0, older = 0, left = 0, black = 0;   // [gfx] own_renderer_only
    uint32_t doubts[static_cast<size_t>(OwnDoubt::Count)] = {};
    uint32_t held = 0;                      // frames that went on showing our last picture because the game did so with its own
    uint32_t marked = 0, marks = 0;         // frames with markers of the game in our scene, and passes of them
    uint32_t people = 0;                    // frames whose picture of where people are is ours
    uint32_t smoothed = 0, fresh = 0, movers = 0, swaying = 0, fed = 0, left_out = 0;
    uint32_t restarts[static_cast<size_t>(own::Restart::Count)] = {};
    float step = 0;
    uint64_t ns = 0;
} g_counts;

// An image of ours can be drawn into it.
bool takes_ours(Texture* t) { return t && tex_gpu(t) && (tex_usage(t) & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && t->b.samples <= 1; }
Fit fit_of(Texture* t, uint32_t level, VkFormat view_format) {
    const VkExtent3D size = tex_image_extent(t, level);
    return {tex_attachment_format(t, view_format), {size.width, size.height}};
}

// [gfx] own_results_stay: a shape of ours was a compute result that only the pool copy has and that cannot be read there. Until then all results go back
// before our passes, as without the switch. Twice as long each time, so that a shape which stays like that is missing ever more rarely. Render thread.
struct GoBack {
    static constexpr uint64_t kPresents = 600;   // guess: 5 to 10 seconds
    uint64_t until = 0, period = 0;              // presents
} g_go_back;

own::Range own_resolve(uint64_t address, uint64_t bytes, bool index) {
    // A result that only shares a page with the range does no harm: the pool has the range's own bytes. Inside our pass nothing can be copied, so this
    // picture lacks the shape.
    if (out_overlaps(address, bytes) && !out_servable(address, bytes) && out_holds(address, bytes)) {
        if (const uint64_t present = counters().presents.load(std::memory_order_relaxed); present >= g_go_back.until) {
            g_go_back.period = std::max(2 * g_go_back.period, GoBack::kPresents);
            g_go_back.until = present + g_go_back.period;
            NXLOG_W(kTag, "a shape of ours is a compute result that only the pool copy has: this picture lacks it, and all results go back for %llu presents",
                    static_cast<unsigned long long>(g_go_back.period));
        }
        return {};
    }
    const BufRef r = resolve_read(address, bytes, index ? kReadIndex : kReadVertex);
    return {r.buffer, r.offset, r.ok};
}

own::Picture own_texture(uint64_t handle) {
    const HandleImage i = replay_handle_image(handle);
    static own::LongMissing missing;
    if (!i.view && i.missing && missing.tell(handle, own::frame_number()))
        NXLOG_I(kTag, "a surface lacks a picture: number 0x%05x with sampler 0x%03x, %s (%dx%d)%s", handle_texture_id(handle), handle_sampler_id(handle), i.missing, i.width,
                i.height, missing.full() ? ". More are not named" : "");
    if (i.volume) return {VK_NULL_HANDLE, i.sampler, i.stamp, i.content, i.view};
    return {i.view, i.sampler, i.stamp, i.content, VK_NULL_HANDLE, i.layers};
}

VkImageView own_probe(uint64_t handle) { return replay_handle_image(handle, HandleUse::Cube).view; }
VkImageView own_flat(uint64_t handle) { return replay_handle_image(handle, HandleUse::Flat).view; }

// The pictures and buffers that this thread got no memory for since it was made: the last one's name goes to last_not_made.
struct Refusals {
    uint64_t before = device().memory_refusals();
    bool name() const noexcept {
        if (device().memory_refusals() == before) return false;
        VkResult why = VK_SUCCESS;
        const char* const what = device().memory_refused(&why);
        own::name_not_made(what, why);
        return true;
    }
};

// Nothing may leave it: it is a thread's.
void start_main() {
    log_set_thread_name("own-start");
    if (!g_start.waits) set_compile_thread_priority();
    const auto t0 = std::chrono::steady_clock::now();
    const Refusals refusals;
    own::pipelines_again();                  // what an earlier try found is over
    bool ok = false;
    own::StartProblem problem = own::StartProblem::Device;
    const char* part = "its cache of pipelines";   // that was being made
    try {
        // Before anything of ours is made: a call that uses what the card does not have need not fail.
        if (const std::string lacks = own::card_lacks(own::card_of(device().physical())); !lacks.empty()) {
            problem = own::StartProblem::Feature;
            part = "the graphics card";
            NXLOG_E(kTag, "this graphics card or its driver does not have what our renderer needs: %s", lacks.c_str());
        }
        own::open_pipelines(device(), config_get_str("gfx", "own_pipeline_cache", "own_pipeline_cache.bin"));
        // Few of them, as the game runs meanwhile and its own pipelines are often made at the same time: two where there are four cores.
        const int64_t threads = config_get_int("gfx", "own_pipeline_threads", 0);
        const auto does = [&](const char* name, auto&& make) { return part = name, make(); };
        ok = problem != own::StartProblem::Feature &&
             (g_start.waits || does("its threads", [&] { return own::start_orders(threads > 0 ? static_cast<unsigned>(std::min<int64_t>(threads, 16)) : std::clamp(host_threads() / 4, 1u, 4u)); })) &&
             does("the renderer", [&] { return g_own.init(device(), own_probe, own_flat); }) && does("putting its picture up", [&] { return g_place.init(device().device(), own::kSlots); }) &&
             does("the game's markers", [&] { return g_marks.init(device(), own::kSlots); }) && !own::pipelines_stopped();
        if (ok) g_own.completion_check([](uint32_t taken) {
            const uint64_t done = proven_completed();
            for (uint32_t i = 0; i < own::kSlots; ++i)
                if (i != taken && g_serial[i] > done) return false;
            return true;
        });
        if (ok) g_own.hand_over(replay_hand_over, static_cast<uint32_t>(std::clamp<int64_t>(config_get_int("gfx", "own_early_parts", 3), 0, 7)));
        if (ok && !g_start.waits) {
            g_own.ahead();
            g_place.ahead();
        }
    } catch (const std::exception& e) {
        ok = false;
        own::no_memory(e);
        own::say_quietly([&] { NXLOG_E(kTag, "%s", e.what()); });
    }
    const auto ms = [](auto since) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count(); };
    Start now = Start::Ready;
    own::NotMadeLast last;
    if (!ok) {
        const bool memory = refusals.name();
        last = own::last_not_made();
        if (problem == own::StartProblem::Device && last.shader) problem = own::StartProblem::Shader;
        if (memory) own::no_memory(VK_ERROR_OUT_OF_DEVICE_MEMORY);   // for a picture or a buffer
        now = problem != own::StartProblem::Feature && !own::pipelines_stopped() && (own::pipelines_short() || last.retry) ? Start::Short : Start::Failed;
        g_start.shorts += now == Start::Short;
        own::end_orders();
        g_marks.shutdown();
        g_place.shutdown();
        g_own.shutdown();
        own::close_pipelines();             // g_own does it only if its own start had begun
    }
    const char* const and_last = last.empty() ? "" : ", and the last thing that the driver did not make was ";
    own::say_quietly([&] {
        if (ok) NXLOG_I(kTag, "our renderer is ready after %.0f ms, %.0f ms after it was asked for", ms(t0), ms(g_start.asked));
        else if (own::pipelines_stopped()) NXLOG_I(kTag, "our renderer did not finish its start: the game ends");
        else if (now == Start::Failed) NXLOG_E(kTag, "our renderer could not start: the game's picture is shown. It failed at %s%s%s", part, and_last, last.text);
        if (now == Start::Short) NXLOG_W(kTag, "our renderer could not start, it is tried again: the game's picture is shown until then. It failed at %s%s%s", part, and_last, last.text);
    });
    if (ok) own::report_start_problem(own::StartProblem::None);
    else if (now == Start::Short) own::report_start_problem(last.retry ? own::StartProblem::Submit : own::StartProblem::Memory);
    else if (!own::pipelines_stopped()) own::cannot_start(true, problem);
    g_start.state.store(now, std::memory_order_release);
    g_start.state.notify_all();
}

void begin() {
    const std::lock_guard lk(g_start.mutex);
    if (g_start.stopped || g_start.state.load(std::memory_order_relaxed) == Start::Runs) return;
    if (g_start.thread.joinable()) g_start.thread.join();   // a try that found no memory: it has ended
    g_start.waits = config_get_bool("gfx", "own_pipelines_wait", false);
    g_start.asked = std::chrono::steady_clock::now();
    g_start.state.store(Start::Runs, std::memory_order_release);
    try {
        if (own::no_threads_for_test == own::NoThreads::All) throw std::bad_alloc();
        g_start.thread = std::thread(start_main);
    } catch (const std::exception& e) {     // or no memory for it
        ++g_start.shorts;                   // first of all: else nobody tries it again, whatever fails in telling it
        g_start.state.store(Start::Short, std::memory_order_release);
        g_start.state.notify_all();
        own::report_start_problem(own::StartProblem::Memory);
        own::say_quietly([&] { NXLOG_W(kTag, "our renderer could not start: no thread (%s), it is tried again", e.what()); });
    }
}

void stood_until(std::chrono::steady_clock::time_point now) {
    if (g_late.standing) g_late.stood += std::chrono::duration<double>(now - g_late.last).count();
    g_late.last = now;
}
// Why a scene cannot be ours. The notice comes once each, as the game's picture can come and go with it. The log has a line each time after one of ours.
enum class Trouble { Shader, Memory, Place };
void tell(Trouble t) noexcept {
    if (own::pipelines_stopped()) return;   // a missing pipeline during exit is expected
    const auto i = static_cast<size_t>(t);
    if (!std::exchange(g_logged[i], true)) own::say_quietly([&] {
        const auto last = own::last_not_made();
        NXLOG_W(kTag, "a scene cannot be ours: %s%s%s", t == Trouble::Shader ? "the driver refused a pipeline that it needs" : t == Trouble::Memory ? "there is no memory for something in it" : "our picture could not be put into the game's image",
                last.empty() ? "" : ". The last thing that was not made: ", last.text);
    });
    if (std::exchange(g_told[i], true)) return;
    own::say_quietly([&] { modnotice::post(modnotice::kHostOwner, modnotice::kLevelWarning,
                    t == Trouble::Shader   ? "{renderer} could not draw this scene. The driver refused a shader pipeline."
                    : t == Trouble::Memory ? "{renderer} ran out of memory for this scene and will retry. Game is shown until then."
                                           : "{renderer} could not put its picture on the screen. Game is shown. The log names the cause."); });
}
void not_yet(bool again = false, bool black = false, bool denied = false) {
    const auto now = std::chrono::steady_clock::now();
    g_steady.whole = 0;
    if (!g_late.scenes) {
        const bool soon = g_steady.back_at != ~0ull && counters().presents.load(std::memory_order_relaxed) - g_steady.back_at < g_steady.kSoon;
        g_steady.need = !soon ? 0 : g_steady.need ? std::min(g_steady.need * 2, g_steady.kMost) : g_steady.kLeast;
    }
    if (!g_late.scenes++) {
        g_late.since = now;
        g_late.made = own::order_counts().made;
    }
    stood_until(now);
    g_late.standing = again;
    g_late.again += again;
    g_late.black += black;
    g_late.denied |= denied;
}
// Ours is whole again, and is it shown? A gap of a scene or two may end at once, but not one for something refused: that can be in view for a scene at a time.
bool short_gap() { return g_late.scenes <= 2 && !g_late.denied; }
bool steady() { return short_gap() || ++g_steady.whole >= g_steady.need; }
bool would_be_steady() { return short_gap() || g_steady.whole + 1 >= g_steady.need; }
void taken_over() {
    const auto now = std::chrono::steady_clock::now();
    g_steady.back_at = counters().presents.load(std::memory_order_relaxed);
    g_steady.whole = 0;
    stood_until(now);
    const own::OrderCounts n = own::order_counts();
    const own::PipelineCounts all = own::pipeline_counts();
    NXLOG_I(kTag, "our picture takes over after %.2f s: %u scenes had to do without it (our last picture was up in %u of them, for %.0f ms in all, black in %u), "
            "%u pipelines were made meanwhile, %u are still to be made. Since the program began %u were ready at once and %u were not, the longest question took %.2f ms", std::chrono::duration<double>(now - g_late.since).count(), g_late.scenes, g_late.again,
            g_late.stood * 1000, g_late.black, n.made - std::min(n.made, g_late.made), n.open, all.ready, all.refused, all.ready_ms);
    g_late = {};
}

// Ours can be used. The first call begins the start if own_begin did not.
bool start() {
    Start now = g_start.state.load(std::memory_order_acquire);
    if (now == Start::Ready) return true;
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    if (now == Start::Short && !g_start.again) g_start.again = present + (own::kPipelineRetry << std::clamp(g_start.shorts, 1u, 6u) >> 1);   // 300, 600, up to 9600
    if (now == Start::Not || (now == Start::Short && present >= g_start.again)) {
        g_start.again = 0;
        begin();
        now = g_start.state.load(std::memory_order_acquire);
    }
    if (now == Start::Runs && g_start.waits) {
        g_start.state.wait(Start::Runs, std::memory_order_acquire);
        now = g_start.state.load(std::memory_order_acquire);
    }
    if (now != Start::Ready && now != Start::Failed) not_yet();
    return now == Start::Ready;
}

// The game's own choices: its render size ([fefw] render_ratio) and its upscaler ([dlss] upscaler). e: the target image's size, which is a
// multiple of the game's with [gfx] scale.
// The scene may begin at the markers, before its final placement. Keep the choice that went into that draw.
DlssChoice g_choice;
own::Smoothing smoothing(const own::Scene& s, Texture* t, uint32_t level, VkExtent2D e, bool pause) {
    g_choice = dlss_choice();
    const VkExtent3D game = tex_extent(t, level);
    const auto scaled = [](uint32_t size, uint32_t image, uint32_t of) { return std::max(1u, static_cast<uint32_t>(uint64_t{size} * image / std::max(of, 1u))); };
    return {g_choice.upscaler, {scaled(s.width, e.width, game.width), scaled(s.height, e.height, game.height)}, g_choice.history_weight, g_choice.sharpness,
            extras::framegen_requested(), pause};
}

// Frame generation takes our depth and motion with our picture, instead of those the game's upscaler may have given it in this frame.
bool feed_framegen(Frame& f) {
    const own::Guides* g = g_own.guides();
    if (!g) return false;
    memory_barrier(f.cb);
    extras::FramegenInputs in;
    in.depth = g->depth;
    in.motion = g->motion;
    in.size = g->size;
    std::copy_n(g->jitter, 2, in.jitter_px);
    in.reset = g->fresh;
    in.camera = g->camera;
    in.source = extras::FgSource::Own;
    in.hold = true;
    in.flip_y = window_origin_mode() == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT;
    extras::framegen_inputs(&device(), f.cb, in);
    return extras::framegen_has_inputs();
}

// A scene of this present keeps the game's picture. Next to one with ours no depth and motion fit both.
void theirs_shown(uint64_t present) {
    const bool alone = own_alone();
    g_theirs_at = present;
    if (!alone || !extras::framegen_requested()) return;
    extras::framegen_leave_out();
    ++g_counts.left_out;
}

// The scene was seen through a window of the same shape (the sizes differ with the upscaler).
bool same_shape(uint32_t width, uint32_t height, VkExtent2D e) {
    return own::same_shape(width, height, e.width, e.height);
}

const char* restart_name(own::Restart r) {
    switch (r) {
        case own::Restart::First: return "nothing before it";
        case own::Restart::Dropped: return "commands dropped";
        case own::Restart::Size: return "another size";
        case own::Restart::Cut: return "the game's cut";
        case own::Restart::Pause: return "a pause";
        case own::Restart::View: return "another view or a frame missed";
        case own::Restart::Away: return "looks elsewhere without a cut";
        case own::Restart::Camera: return "a camera that cannot be followed";
        case own::Restart::Upscaler: return "another upscaler";
        case own::Restart::Unfinished: return "a picture left unfinished";
        case own::Restart::Colors: return "another display mode";
        case own::Restart::Anew: return "the game's new view";
        default: return "unknown";
    }
}

void report(const own::FrameScene& scene, VkExtent2D e, VkFormat format, bool first) {
    const auto& st = g_own.stats();
    const own::Scene& sc = *scene.world;
    NXLOG_I(kTag, "%ux%u: %u objects, %u draws, %u instances, %u vertex binds, dropped %u, unsupported %u, invalid %u, materials %u, textures %u (%u missing), record %.3f ms",
            e.width, e.height, sc.objects, st.draws, st.instances, st.vertex_binds, st.dropped, sc.unsupported, sc.invalid, st.materials, st.textures,
            st.textures_missing, g_counts.placed ? static_cast<double>(g_counts.ns) * 1e-6 / g_counts.placed : 0.0);
    NXLOG_I(kTag, "%s under the menus: %u frames, VkFormat %d%s; the game's shown: not drawn %u (%u after a failed submission), no target %u, other shape %u, second scene of a frame %u",
            first ? "our picture is" : "our picture was", g_counts.placed, static_cast<int>(format), extras::hdr_game_pq() ? " (HDR)" : "", g_counts.not_drawn, g_counts.unproven,
            g_counts.no_target, g_counts.other_shape, g_counts.twice);
    if (g_counts.marks)
        NXLOG_I(kTag, "the game's markers are in our scene in %u of %u frames, %.1f passes a frame, clear of our people in %u", g_counts.marked, g_counts.placed,
                static_cast<double>(g_counts.marks) / std::max(1u, g_counts.marked), g_counts.people);
    if (g_counts.held) NXLOG_I(kTag, "the game held its picture in %u frames, and ours stayed up", g_counts.held);
    if (g_counts.smoothed) {
        std::string why;
        for (size_t i = 1; i < std::size(g_counts.restarts); ++i)
            if (const uint32_t n = g_counts.restarts[i]) why += (why.empty() ? " (" : ", ") + std::string(restart_name(static_cast<own::Restart>(i))) + " " + std::to_string(n);
        if (!why.empty()) why += ")";
        NXLOG_I(kTag, "smoothed by %s in %u of %u frames, drawn for a %ux%u view; anew %u times%s, else the camera went at most %.2f a frame; "
                "%.1f things a frame that moved by themselves and %.1f that the wind moved; depth and motion given to frame generation %u times, left out of it %u times",
                render_status::backend_name(g_own.upscaler()), g_counts.smoothed, g_counts.placed, sc.width, sc.height, g_counts.fresh, why.c_str(), g_counts.step,
                static_cast<double>(g_counts.movers) / g_counts.smoothed, static_cast<double>(g_counts.swaying) / g_counts.smoothed, g_counts.fed, g_counts.left_out);
        if (!first && g_counts.fresh * 10 > g_counts.smoothed)
            NXLOG_W(kTag, "the smoothing began anew in %u of %u frames, so edges flicker%s", g_counts.fresh, g_counts.smoothed, why.c_str());
    }
    const OwnSkipped& k = g_skipped;
    const double all = std::max(1u, g_counts.placed);
    NXLOG_I(kTag, "textures looked up: %.1f a frame, %.1f of them known from the frame before", k.textures_asked / all, k.textures_known / all);
    if (!own::only()) return;
    const auto doubts = [](OwnDoubt d) { return g_counts.doubts[static_cast<size_t>(d)]; };
    const double n = std::max(1u, g_counts.without_theirs);
    NXLOG_I(kTag, "the game's scene was left out of %u of %u frames: a frame %.1f passes, %.0f draws, %.0f dispatches, %.0f clears, %.0f copies, %.1f upscaler runs, sorted out in %.3f ms; "
            "%u passes drawn for something unknown in them, %u marks of recordings run again; textures made current %u (%.2f ms in all), waiting %u; "
            "its end in a later submission %u, our last picture again %u, an older one %u, neither %u, black %u; not left out because of the graph's end %u, a second one or a change in it %u, "
            "no scene %u, another target %u, the frame before %u",
            g_counts.without_theirs, g_counts.placed, k.passes / n, k.draws / n, k.dispatches / n, k.clears / n, k.copies / n, k.others / n,
            static_cast<double>(k.ns) * 1e-6 / n, k.drawn_passes, k.again,
            k.textures, static_cast<double>(k.texture_ns) * 1e-6, k.textures_waiting, g_counts.later, g_counts.shown_again, g_counts.older, g_counts.left, g_counts.black, doubts(OwnDoubt::Ahead),
            doubts(OwnDoubt::Refused), doubts(OwnDoubt::Scene), doubts(OwnDoubt::Target), doubts(OwnDoubt::Before));
}

// The next of the renderer's slots, once the graphics card is proven to be done with it. They go round once per presented frame, so the submission
// that used it before has been handed over. After a failed one the timeline moves on without the card: then no slot is used until a later submission
// has finished. Every slot stays where it is until then, so nothing that the card may still read is written or given back.
bool take_slot(const Frame& f, uint32_t& slot) {
    const uint32_t next = g_slot % own::kSlots;
    if (std::exchange(own_no_slot_for_test, false)) return false;
    if (!wait_serial(g_serial[next], UINT64_MAX) || proven_completed() < g_serial[next]) return false;
    ++g_slot;
    slot = next;
    g_serial[slot] = f.serial;
    return true;
}

bool not_ready() {
    own::g_settled.store(0, std::memory_order_relaxed);
    return g_ready = false;
}

// Our picture can go in there.
bool fits(const own::GraphFrame& graph, const OwnGoal& goal) {
    return takes_ours(goal.texture) && same_shape(graph.width, graph.height, fit_of(goal.texture, goal.level, goal.view_format).extent) &&
           tex_attachment_view(goal.texture, goal.level, goal.layer, 1, goal.view_format);   // the very one; the texture keeps it
}

// Into the same kind of target our picture went the last time, so the pipeline and our images are there. Another one gets ours over the game's once.
bool as_before(const own::GraphFrame& graph, const OwnGoal& goal) { return fits(graph, goal) && fit_of(goal.texture, goal.level, goal.view_format) == g_fit; }

// The marks that wait for a scene, or for one that was lost.
own::SceneMarks waiting(const own::FrameScene& scene) {
    if (scene.world) return own::marks_waiting(scene);
    if (!scene.lost) return {};
    own::FrameScene of = scene;
    of.world = scene.lost;
    return own::marks_waiting(of);
}

// The scene goes on from another one: the same view in the next frame, without a mark (SceneMarks). Only then ours is as good as certain, and if it fails all the
// same, the picture of the other one fits. Of a scene that was lost only the view is known.
bool goes_on(const own::GraphFrame& graph, const own::FrameScene& scene, const Point& from) {
    const own::Scene* s = scene.world ? scene.world.get() : scene.lost.get();
    if (!s || !from.any || graph.breaks != from.breaks || graph.frame - from.frame > kNext || s->any() || waiting(scene).any()) return false;
    if (s->view_id && from.view && s->view_id != from.view) return false;
    if (!scene.world || !from.camera_known) return s->view_id && s->view_id == from.view;
    return !(s->has_previous && std::memcmp(s->previous_view_projection, from.camera, sizeof from.camera));
}
Point point_of(const own::GraphFrame& graph, const own::FrameScene& scene) {
    Point p = {true, graph.frame, graph.breaks, scene.world != nullptr};
    if (scene.world) std::copy_n(scene.world->view_projection, 16, p.camera);
    if (scene.world || scene.lost) p.view = (scene.world ? scene.world : scene.lost)->view_id;
    return p;
}

// Something else was up, or nobody knows what the image holds, or it is of another place.
void lose() { g_kept = {}; }
void lose_all() { g_kept = g_last = {}; }   // the image itself is not to be trusted
// A new picture is in our image and did not go into the game's: no set of g_place was written for it. The last one's still names the image if that is the same.
void drawn_only(const Kept& now) {
    const uint32_t set = g_last.set;
    g_last = now.view && now.view == g_last.view ? now : Kept();
    if (g_last.view) g_last.set = set;
}

// Our last picture is of the same stretch of frames.
bool recent(const own::GraphFrame& graph) {
    const auto apart = static_cast<int32_t>(graph.frame - g_kept.of.frame);
    return g_kept.view && graph.breaks == g_kept.of.breaks && std::abs(apart) <= static_cast<int32_t>(kRecent);
}
// Whether our last picture fits a graph whose scene is left out and has no picture of its own: it is of the same place and time. Else it is the last resort (g_last).
// A graph whose passes were called was asked before they were left out (own_may_skip). For one whose passes were not, on: its scene goes on from the last one. One that
// comes so late that the picture is newer gets it all the same: the image may be the newer frame's by now.
bool may_stand(const own::GraphFrame& graph, bool on) {
    return recent(graph) && (on || !graph.uncalled.load(std::memory_order_acquire) || static_cast<int32_t>(graph.frame - g_kept.of.frame) < 0);
}

bool late(const own::GraphFrame& graph) { return graph.met_at != ~0ull && graph.met_at != counters().presents.load(std::memory_order_relaxed); }

// Our last picture went in at most `after` presents ago, and no scene had the game's since.
bool still_up(const own::GraphFrame& graph, uint64_t present, uint64_t after) {
    return g_kept.view && graph.breaks == g_kept.of.breaks && !g_discarded.load(std::memory_order_acquire) && g_ours_at != ~0ull &&
           present - g_ours_at <= after && (g_theirs_at == ~0ull || g_theirs_at < g_ours_at);
}

// The graph's scene should have been read and was not (FrameScene::lost). Our last picture stands in for it, so that one bad read is no flash of the game's, but only
// when it is as good as this frame's: just drawn, of the same view, no cut said or possibly missed. With markers in either of the two it does not: the last one's
// are in our picture and would be shown for this one's. Then an honest frame of the game's is better. half: ours is shown on one half now. The last one must have
// been shown in the same way.
bool stands_in(const own::GraphFrame& graph, const own::FrameScene& scene, uint64_t present, bool half) {
    const own::Scene& s = *scene.lost;
    if (!still_up(graph, present, kStandsAfter) || g_whole == half || graph.frame - g_kept.of.frame > kStandsIn || late(graph) || present == g_present || g_debtor) return false;
    if (graph.forbidden.load(std::memory_order_acquire) || graph.marked || g_kept.marked || !s.view_id || s.view_id != g_kept.of.view || s.any()) return false;
    return !waiting(scene).any();
}

// Which submission has the picture of which frame, for the last few: one can be thrown away after its frame is over.
struct {
    std::mutex mutex;
    struct { uint64_t serial = 0; uint32_t frame = 0; } last[16];
    size_t next = 0;
} g_in_flight;
uint32_t g_shown_in = 0;                    // the frame that has our picture in g_ours_in
void remember(uint64_t serial, uint32_t frame) {
    g_shown_in = frame;
    std::lock_guard<std::mutex> lk(g_in_flight.mutex);
    g_in_flight.last[g_in_flight.next++ % std::size(g_in_flight.last)] = {serial, frame};
}

// Submissions were thrown away since the last look: nobody knows which of our pictures ran, and a scene that was begun is not there.
bool forget_discarded() {
    if (!g_discarded.exchange(false)) return false;
    g_covered.discard();
    g_own.discard();
    g_open = {};
    not_ready();
    lose_all();
    return true;
}

// The turn of our picture in this presented frame. Without a slot (take_slot) nothing is recorded in it.
struct Turn { uint32_t slot; bool pause, proven; };
Turn take_turn(const Frame& f, uint64_t present) {
    Turn t = {0, g_drawn_at != ~0ull && present - g_drawn_at > kPausePresents, false};
    g_present = present;
    t.proven = take_slot(f, t.slot);
    if (!t.proven) ++g_counts.unproven;
    return t;
}

own::FrameScene for_drawing(const own::FrameScene& scene) {
    g_own.set_scene_shading_rate(replay_scene_shading_rate());
    own::FrameScene s = scene;
    s.missed = own::marks_waiting(s);
    return s;
}

bool no_canvas(uint64_t present) { return g_no_canvas.tried != ~0ull && present - g_no_canvas.seen < own::kPipelineRetry; }

// The graph that had the turn did not get its picture in its frame.
void lost_turn(uint64_t present) {
    if (!g_debtor || g_debt_present == present) return;
    NXLOG_W(kTag, "a frame without the game's scene did not get our picture: the scene is drawn again for a while");
    g_debtor = nullptr;
    g_wait_until = present + kWaitPresents;
    not_ready();
}
}  // namespace

OwnSkipped& own_skipped() { return g_skipped; }

// The game's passes were not called for this graph, and there is no new picture of ours in place of its scene. The log says why: each case once, and then with its
// number at most every 300 presents.
static OwnMissed g_missed;
const OwnMissed& own_missed() { return g_missed; }
static void missed(const own::GraphFrame& graph, own::Shown why, OwnInstead instead) {
    if (!graph.uncalled.load(std::memory_order_acquire)) return;
    struct Case { own::Shown why; OwnInstead instead; uint32_t times; uint64_t said; };
    static std::array<Case, 24> cases = {};
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    g_missed = {why, instead, g_missed.times + 1};
    const auto c = std::find_if(cases.begin(), cases.end(), [&](const Case& x) { return !x.times || (x.why == why && x.instead == instead); });
    if (c == cases.end()) return;
    if (c->times++ && present - c->said < 300) return;
    c->why = why;
    c->instead = instead;
    c->said = present;
    constexpr const char* kInstead[] = {"our last picture is up", "black is up", "what is left of the game's scene is up", "an older picture of ours is up"};
    NXLOG_W(kTag, "the game's scene was not called and ours is missing (%s): %s (%u times)", own::shown_name(why), kInstead[static_cast<size_t>(instead)], c->times);
}
bool own_marks_throw_for_test = false;
bool own_place_throws_for_test = false;

bool own_results_stay() {
    static const bool on = config_get_bool("gfx", "own_results_stay", true);
    return on;
}

bool own_results_go_back() { return counters().presents.load(std::memory_order_relaxed) < g_go_back.until; }
bool own_turns_for_all_for_test = false;

bool own_late(own::GraphFrame& graph) {
    if (graph.met_at == ~0ull) graph.met_at = counters().presents.load(std::memory_order_relaxed);
    if (graph.needs_cover && !graph.over) g_covered.require_cover(graph.frame);
    return late(graph);
}

void own_theirs() { lose(); }

render_status::Scene scene_status(own::Shown shown, own::View view, const char* problem, bool whole, bool missing) {
    using own::Shown;
    using render_status::Picture;
    // The view may have changed after drawing. A picture already placed wins over the new selection.
    switch (shown) {
        case Shown::Ours: return {whole ? Picture::Native : Picture::Split, missing ? "Some objects in this scene could not be drawn by {renderer}." : ""};
        case Shown::Kept:
        case Shown::StoodIn:
        case Shown::Again:
        case Shown::Older: return {whole ? Picture::Native : Picture::Split, "Showing the previous {renderer} picture."};
        case Shown::Black:
        case Shown::Left: return {Picture::Native, "{renderer} had no picture for this frame."};
        case Shown::Dropped: return {Picture::None, "The frame was discarded before it could be shown."};
        default: break;
    }
    if (problem) return {Picture::Game, problem};
    if (view == own::View::Game) return {Picture::Game, "The comparison view shows Game."};
    switch (shown) {
        case Shown::Nothing:
        case Shown::No3D:
        case Shown::Empty: return {Picture::None, "No 3D scene (movie, menu or loading)."};
        case Shown::OtherShape: return {Picture::Game, "{renderer} needs matching render and output aspect ratios."};
        case Shown::Starting: return {Picture::Game, "{renderer} is preparing this scene."};
        case Shown::Held: return {Picture::Game, "Showing the previous Game picture."};
        case Shown::Covered: return {Picture::Game, "Game drew over the {renderer} scene."};
        case Shown::NotDrawn: return {Picture::Game, "{renderer} could not draw this scene."};
        case Shown::Views:
        case Shown::Second: return {Picture::Game, "{renderer} cannot show multiple views in this frame."};
        case Shown::Unsure:
        case Shown::NotRead:
        case Shown::Unreadable: return {Picture::Game, "{renderer} could not read enough of this scene."};
        case Shown::Late:
        case Shown::Marked: return {Picture::Game, "{renderer} missed this frame."};
        case Shown::Changed: return {Picture::Game, "The scene changed before {renderer} could draw it."};
        default: return {Picture::Game, "{renderer} cannot replace this scene."};
    }
}

render_status::Scene own_status(uint32_t frame) {
    if (own::view() == own::View::Game && g_start.state.load(std::memory_order_acquire) == Start::Ready) g_own.collect_finished();
    const auto shown = own::shown_in(frame);
    auto s = scene_status(shown, own::view(), own::start_problem(), g_whole, g_missing);
    s.detail = own::shown_name(shown);
    if (shown == own::Shown::Ours) {
        const auto render = g_own.render_size();
        s.configured = g_choice.configured;
        s.selected = g_choice.upscaler;
        s.actual = g_own.stats().smoothed ? g_own.upscaler() : render_status::Backend::Unknown;
        s.render_w = int(render.width);
        s.render_h = int(render.height);
        s.output_w = int(g_fit.extent.width);
        s.output_h = int(g_fit.extent.height);
    }
    return s;
}

bool own_alone() {
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    return g_ours_at == present && g_theirs_at != present && g_whole;
}

void own_presented_new(uint64_t present) { g_new_at = present; }
uint64_t own_new_picture_at() { return g_new_at; }

// Unlike the loading counter, a minimised window or a failed submission cannot confirm a cover.
static bool current_cover(uint32_t frame, bool alone) {
    return g_kept.sight && g_kept.of.frame == frame &&
           own::CoveredFrames::current(frame, g_kept.sight.get(), own::shown_in(frame), alone, g_discarded.load());
}
bool own_cover_may_present(uint32_t frame, bool again, bool alone, bool& require_picture) {
    require_picture = g_covered.protected_picture() || g_kept.sight;
    if (g_covered.needed() && !again) submit_before_present();   // see a batch refusal before acquiring a window image
    if (g_covered.may_present(frame, again, current_cover(frame, alone))) return true;
    if (!again) {
        own::shown(frame, own::Shown::Dropped);
        NXLOG_W(kTag, "hidden ground: no finished cover, keeping the last frame on screen");
        g_wait_until = counters().presents.load(std::memory_order_relaxed) + kWaitPresents;
        not_ready();
        lose_all();
    }
    return false;
}
void own_cover_presented(uint32_t frame, bool alone) {
    g_covered.presented(current_cover(frame, alone) ? g_kept.sight.get() : nullptr, g_kept.of.view);
}

// It draws the game's scene over ours when ours is there already, in this target or by this graph. Another view or a menu's picture leaves ours alone,
// and what ran before ours is under it.
void own_repeated(const own::GraphFrame& graph, const Texture* target, uint32_t level, uint32_t layer) {
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    if (g_ours_at != present) return;
    if (graph.ours_at == present || (target && target == g_ours_in.texture && level == g_ours_in.level && layer == g_ours_in.layer)) {
        theirs_shown(present);
        own_theirs();
        own::shown(g_shown_in, own::Shown::Covered);
    }
}

static bool native_scene(const own::FrameScene* scene, const extras::HdrState& hs) {
    return scene && scene->effects ? scene->effects->tone.native_hdr : hs.game_pq;
}

own::Output own_output(VkFormat target, const own::FrameScene* scene) {
    own::Output out;
    const extras::HdrState hs = extras::hdr_state();
    const bool native = native_scene(scene, hs);
    if (!own::Place::holds_highlights(target) || !(native || hs.scene_hdr)) return out;
    out.encoding = own::Output::Encoding::Linear;
    // The game's own curve goes above an ordinary white only where the runtime extends it (hdr_nvn.cpp), and it leaves a ratio of 1 alone.
    if (!native && hs.peak_ratio > 1.001f && extras::settings().hdr.gt_tonemap) out.peak = hs.peak_ratio;
    if (native) {                           // the game's own HDR picture: 1.0 is the curve's unit, and an ordinary white lies above it
        const own::ToneCurve tone = scene && scene->effects ? scene->effects->tone : own::ToneCurve();
        out.peak = tone.peak;
        out.gain = tone.white;
        out.wide = true;                    // it has BT.2020 primaries up to the end, and takes stored colours for Display P3
    }
    return out;
}

own::View own_view(own::GraphFrame& graph) {
    if (graph.skipping || graph.uncalled.load(std::memory_order_acquire)) return own::View::Own;
    if (!std::exchange(graph.view_known, true)) graph.view = own::view();
    return graph.view;
}

bool own_can_wait(own::GraphFrame& graph) {
    return !graph.skipping && !graph.uncalled.load(std::memory_order_acquire) && own_view(graph) == own::View::Own && g_waited < kWaitsMost;
}

bool own_may_skip(own::GraphFrame& graph, OwnAhead ahead, const OwnGoal& goal) {
    if (graph.skipping) return !graph.over || graph.uncalled;
    if (graph.over || late(graph) || !own::only()) return false;
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    lost_turn(present);
    if (own_view(graph) != own::View::Own) return not_ready();   // back in this view our picture has to go in once before the scene goes
    const auto no = [&](OwnDoubt d) { graph.doubt = static_cast<uint8_t>(d); return false; };
    if (ahead == OwnAhead::No) return no(OwnDoubt::Ahead);
    if (graph.refused.load(std::memory_order_acquire)) return no(OwnDoubt::Refused);
    if (!graph.read.load(std::memory_order_acquire) || !graph.width) return no(OwnDoubt::Scene);
    if (graph.left || g_discarded.load(std::memory_order_relaxed) || g_debtor || !g_ready || present < g_wait_until || present == g_present || no_canvas(present) ||
        !graph.scene || !graph.scene->world || !recent(graph) || !goes_on(graph, *graph.scene, g_kept.of))
        return no(OwnDoubt::Before);
    const auto& world = *graph.scene->world;
    if (graph.forbidden.load() || (world.sight && !g_covered.ready(graph.cover_frames, graph.frame, *world.sight, world.view_id)) ||
        (graph.cover_frames && !world.sight)) return no(OwnDoubt::Before);
    if (!own::after_resize(g_kept.of.frame) || !own::after_resize(graph.frame) || graph.width != g_kept.scene.width || graph.height != g_kept.scene.height ||
        !as_before(graph, goal)) {
        own::g_settled.store(0);
        return no(OwnDoubt::Target);
    }
    g_debtor = &graph;
    g_debt_present = present;
    if (world.sight) {
        graph.needs_cover = true;
        g_covered.require_cover(graph.frame);
    }
    g_counts.later += ahead == OwnAhead::Later;
    return graph.skipping = true;
}

bool own_canvas_wanted(own::GraphFrame& graph, OwnAhead ahead, const OwnGoal& goal) {
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    if (graph.left || graph.over || late(graph) || g_discarded.load(std::memory_order_relaxed)) return false;
    if (g_open.graph == &graph && g_open.present == present) return g_open.scene != nullptr;
    if (own_view(graph) != own::View::Own || ahead == OwnAhead::No || !graph.scene || graph.refused.load(std::memory_order_acquire)) return false;
    // Also in the first frame at another size or back in this view: if ours fails there all the same, the markers are missing for that one frame. Not after a
    // failure, not before ours was up at all, and not while ours is whole but the game's stays a little longer.
    const bool ready = g_ready || (g_drawn_at != ~0ull && present >= g_wait_until && would_be_steady());
    return ready && present != g_present && (!g_debtor || g_debtor == &graph || own_turns_for_all_for_test) && fits(graph, goal) &&
           g_place.ready(fit_of(goal.texture, goal.level, goal.view_format).format);   // asked for here at the latest: a picture that cannot go in would take them with it
}

bool own_canvas_waits() {
    if (g_no_canvas.tried == ~0ull) return false;
    g_no_canvas.seen = counters().presents.load(std::memory_order_relaxed);
    return g_no_canvas.seen - g_no_canvas.tried < own::kPipelineRetry;
}

// The game's markers keep clear of people by this picture. Where it cannot be filled it stays as it is: nobody is there.
static void put_people(Frame& f, uint32_t slot, const own::Between& scene, const OwnGoal& to) {
    if (!scene.people || !takes_ours(to.texture)) return;
    const Fit fit = fit_of(to.texture, to.level, to.view_format);
    if (fit.format != own::Marks::kPeople) return;
    const VkImageView view = tex_attachment_view(to.texture, to.level, to.layer, 1, to.view_format);
    if (!view) return;
    if (tex_wants_refill(to.texture)) tex_ensure_current(to.texture, f);
    tex_transition(to.texture, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    g_marks.people(f.cb, slot, scene, view, fit.extent);
    memory_barrier(f.cb);
    tex_mark_gpu_written(to.texture);
    ++g_counts.people;
}

namespace {
// An exception while a frame's picture is recorded: the submission is dropped then, and own_discard finds a frame only after remember().
struct Thrown {
    uint32_t frame;
    int before = std::uncaught_exceptions();
    ~Thrown() { if (std::uncaught_exceptions() > before) own::shown(frame, own::Shown::Dropped); }
};
}  // namespace

const OwnCanvas* own_canvas(Frame& f, own::GraphFrame& graph, const OwnGoal& goal, bool over, const OwnGoal& people, const own::GraphFrame* whose) {
    const Thrown thrown{graph.frame};
    static OwnCanvas canvas;
    const uint64_t t0 = FrameLimiter::now_ns(), present = counters().presents.load(std::memory_order_relaxed);
    cmdq::Direct direct;
    const bool top_first = window_origin_mode() != NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT;
    // Only one graph of a frame has its scene left out or gets our picture, so this cannot be. If it is all the same, ours is not drawn.
    const bool mixed = people.texture && whose != &graph;
    static uint64_t said = ~0ull;
    if (mixed && (said == ~0ull || present - said >= 300)) {
        said = present;
        NXLOG_E(kTag, "our picture is left out: the picture of where people are is another scene's");
    }
    if (g_open.graph != &graph || g_open.present != present) {
        const Turn turn = take_turn(f, present);
        g_open = {&graph, present, turn.slot, nullptr, false, false, fit_of(goal.texture, goal.level, goal.view_format)};
        const VkExtent2D e = g_open.fit.extent;
        if (turn.proven && !mixed) replay_handle_images_begin();
        const Refusals refusals;
        if (turn.proven && !mixed)
            g_open.scene = g_own.scene(f.cb, turn.slot, for_drawing(*graph.scene), e, top_first, VK_NULL_HANDLE, own_resolve, own_texture,
                                       smoothing(*graph.scene->world, goal.texture, goal.level, e, turn.pause), true);
        refusals.name();
        if (!g_open.scene && turn.proven && !mixed && g_own.short_of_memory()) not_ready();
        if (g_open.scene) {
            g_marks.use(turn.slot, *g_open.scene);
            put_people(f, turn.slot, *g_open.scene, people);
            ++g_counts.marked;
            if (g_open.scene->marks) g_no_canvas = {}, g_waited = 0;
            else g_no_canvas = {present, present};
        }
    } else if (mixed) {
        g_open.scene = nullptr;
    }
    const own::Between* s = g_open.scene;
    if (!s || !s->marks) return nullptr;
    g_serial[g_open.slot] = f.serial;
    if (over && !std::exchange(g_open.over, true)) {
        if (std::exchange(g_open.on, false)) g_marks.off(f.cb, g_open.slot, *s);
        g_own.air(f.cb);
    }
    if (!std::exchange(g_open.on, true)) g_marks.on(f.cb, g_open.slot, *s);
    canvas.color = s->marks->view;
    canvas.depth = s->depth->view;
    canvas.motion = s->motion ? s->motion->view : VK_NULL_HANDLE;
    canvas.numbers = s->numbers ? s->numbers->view : VK_NULL_HANDLE;
    canvas.color_format = s->marks->format;
    canvas.depth_format = own::kDepthFormat;
    canvas.extent = {s->color->extent.width, s->color->extent.height};
    canvas.width = graph.width;
    canvas.height = graph.height;
    canvas.scale = static_cast<float>(canvas.extent.width) / static_cast<float>(graph.width);
    if (canvas.scale == 1.0f) canvas.scale = std::nextafter(1.0f, 2.0f);
    for (int i = 0; i < 2; ++i) canvas.shift[i] = s->jitter[i] - s->game_jitter[i];
    ++g_counts.marks;
    g_counts.ns += FrameLimiter::now_ns() - t0;
    return &canvas;
}

void own_settle(own::GraphFrame& graph, bool at_place) {
    if (own::reading_mode() != own::ReadingMode::Thread) return;
    if (!at_place && !graph.closed.load(std::memory_order_acquire)) return;   // the game still records it, and may promise its scene only now
    if (!graph.reading) return;
    const auto reading = std::exchange(graph.reading, nullptr);
    reading->wait();
    const auto& world = reading->scene.world;
    if (!world || !world->shows()) return;   // as a graph whose scene was not read
    graph.width = world->width;
    graph.height = world->height;
    graph.scene = std::shared_ptr<const own::FrameScene>(reading, &reading->scene);
    own::scene_read(graph);
}

void own_not_called(own::GraphFrame& graph) {
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    lost_turn(present);
    if (g_debtor || present == g_present || late(graph)) return;
    g_debtor = &graph;
    g_debt_present = present;
}

uint64_t own_things_left_out() { return g_things_left_out; }

bool own_place(Frame& f, own::GraphFrame& graph, const own::FrameScene* scene, float gain) {
    // A covered scene can never use an older image or the target's previous contents. Even a unit visible one frame ago may be hidden now.
    const bool must = graph.skipping;
    if (must && scene && scene->world) g_things_left_out += scene->world->objects;
    const own::View view = own_view(graph);
    const bool wanted = view != own::View::Game, half = !must && view == own::View::Split;
    const auto says = [&](own::Shown what) { own::shown(graph.frame, what); };
    const Thrown thrown{graph.frame};
    if (own::marking() && scene && scene->world) own::mark_scene(*scene->world);
    // The game holds its last picture and draws no scene. Ours stays up too, if it was up until now.
    const bool held = !must && scene && scene->held;
    if (held) {
        const uint64_t present = counters().presents.load(std::memory_order_relaxed);
        if (!wanted || !still_up(graph, present, kHeldAfter) || graph.refused.load(std::memory_order_acquire)) {
            if (wanted) says(own::Shown::Held);
            own_theirs();
            return false;
        }
    }
    const bool refused = graph.refused.load(std::memory_order_acquire);
    const bool stands = !must && !held && scene && !scene->world && scene->lost && wanted && !refused && stands_in(graph, *scene, counters().presents.load(std::memory_order_relaxed), half);
    if (!must && !held && !stands && (!scene || !scene->world || !wanted || refused)) {
        if (refused) says(own::Shown::Refused);
        else if (wanted) says(own::why_none(scene));
        own::g_settled.store(0);
        own_theirs();
        return false;
    }
    if (!start()) {
        says(g_start.state.load(std::memory_order_relaxed) == Start::Failed ? own::Shown::NotDrawn : own::Shown::Starting);
        if (must) missed(graph, own::Shown::NotDrawn, OwnInstead::Theirs);
        return not_ready();
    }
    forget_discarded();
    const uint64_t present = counters().presents.load(std::memory_order_relaxed);
    const bool known = scene && scene->world;
    Texture* t = graph.target.get();
    if (!takes_ours(t) || !tex_attachment_view(t, graph.level, graph.layer, 1, graph.view_format)) {
        ++g_counts.no_target;
        says(own::Shown::NoTarget);
        if (must) missed(graph, own::Shown::NoTarget, OwnInstead::Theirs);
        own_theirs();
        if (known) theirs_shown(present);
        return not_ready();
    }
    const Fit fit = fit_of(t, graph.level, graph.view_format);
    const VkExtent2D e = fit.extent;
    lost_turn(present);
    const bool after = late(graph);          // its frame is over: this scene is not drawn any more, and the turn is another one's
    const bool begun = g_open.graph == &graph && g_open.present == present && (!g_open.scene || g_open.fit == fit);   // markers came before
    const bool free = !after && (begun || (present != g_present && (!g_debtor || (must && g_debtor == &graph))));
    const bool shape = known && same_shape(scene->world->width, scene->world->height, e);
    if (known && !shape) ++g_counts.other_shape;
    else if (known && !free) ++g_counts.twice;
    const bool forbidden = graph.forbidden.load(std::memory_order_acquire);
    const bool protected_scene = forbidden || graph.needs_cover;
    bool draw = shape && free && !forbidden;
    if (!draw && !must && !held && !stands) {
        says(after ? own::Shown::Late : shape ? own::Shown::Second : own::Shown::OtherShape);
        if (!shape) own_theirs();
        if (known) theirs_shown(present);
        return false;
    }

    const bool uncalled = graph.uncalled.load(std::memory_order_acquire), on = uncalled && scene && goes_on(graph, *scene, g_seen);
    if (free && !held) g_seen = scene ? point_of(graph, *scene) : Point();
    if (draw && !must && no_canvas(present)) {   // the game's picture has the markers
        if (begun && g_open.scene) g_serial[g_open.slot] = f.serial;
        g_open = {};
        ++g_counts.not_drawn;
        says(own::Shown::NotDrawn);
        own_theirs();
        theirs_shown(present);
        return not_ready();
    }
    const uint64_t t0 = FrameLimiter::now_ns();
    cmdq::Direct direct;   // [nvn] replay_threads: its calls are not all known to the worker's queue
    if (forget_discarded() && begun) draw = false;
    uint32_t slot = 0;
    const VkFormat format = fit.format;
    VkImageView picture = VK_NULL_HANDLE;
    bool waits = false, denied = false;      // it is not drawn because a pipeline for it is not ready, or because the driver refused one
    Kept now;                                // what our image holds once ours is in
    if (draw) {
        const own::Output out = own_output(format, scene);
        now = {VK_NULL_HANDLE, e, out.encoding == own::Output::Encoding::Linear, out.wide, kNoSet, g_seen, begun, {scene->world->width, scene->world->height}};
        const Refusals refusals;
        bool tried = false;                  // the renderer was asked, so it knows whether our last picture is still there (kept)
        if (begun) {
            slot = g_open.slot;
            if (g_open.scene) {
                tried = true;
                g_serial[slot] = f.serial;
                if (g_open.on) g_marks.off(f.cb, slot, *g_open.scene);
                replay_handle_images_begin();
                picture = g_own.finish(f.cb, out);
            }
        } else {
            const Turn turn = take_turn(f, present);
            slot = turn.slot;
            tried = turn.proven;
            if (tried) replay_handle_images_begin();
            if (tried)
                picture = g_own.record(f.cb, slot, for_drawing(*scene), e, window_origin_mode() != NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT, VK_NULL_HANDLE, own_resolve,
                                       own_texture, out, smoothing(*scene->world, t, graph.level, e, turn.pause));
        }
        refusals.name();
        g_open = {};
        if (forget_discarded()) picture = VK_NULL_HANDLE;   // the queue refused a part of it just now ([gfx] own_early_parts): nobody knows what our image holds
        if (picture) {
            const own::Stats& st = g_own.stats();
            g_counts.smoothed += st.smoothed;
            g_counts.fresh += st.fresh;
            if (st.fresh) ++g_counts.restarts[static_cast<size_t>(st.restart)];
            g_counts.step = std::max(g_counts.step, st.step);
            g_counts.movers += st.movers;
            g_counts.swaying += st.swaying;
        }
        g_ready = picture != VK_NULL_HANDLE;
        if (picture) {
            g_drawn_at = present;
            own::marks_drawn(*scene);
        } else {
            waits = (tried || begun) && g_own.waits();   // begun: the renderer may have said so when the markers came
            denied = (tried || begun) && !waits && g_own.refused();
            if ((tried || begun) && !waits && (denied || g_own.short_of_memory())) tell(g_own.refused_by_driver() ? Trouble::Shader : Trouble::Memory);
            if (!waits) ++g_counts.not_drawn;
            if (tried && !g_own.kept()) lose_all();
        }
    } else if (stands) {
        g_present = present;                 // no other scene of this present gets one of ours
    } else if (!held && !after) {
        g_ready = false;
    }
    const Kept* old = nullptr;               // the one of ours that goes in again
    if (!picture && !protected_scene && (must || held || stands)) {
        const auto same_size = [&](const Kept& k) { return k.view && k.extent.width == e.width && k.extent.height == e.height; };
        if ((held || stands || may_stand(graph, on)) && same_size(g_kept)) old = &g_kept;
        else if (must && same_size(g_last)) old = &g_last;
        if (old) {
            picture = old->view;
            slot = old->set;
            g_serial[slot] = f.serial;
        }
    }
    const bool older = old == &g_last;
    const bool left = !picture && must && !protected_scene && tex_has_content(t);   // nothing goes over it
    if (waits || denied) not_yet(picture != VK_NULL_HANDLE, !picture && must && !left, denied);
    if (!g_ready && !held && !stands) {
        not_ready();
        g_wait_until = present + kWaitPresents;
    }
    if ((!picture || older) && must && !after) own_theirs();   // what was up before it does not go on
    if (!picture && !must) {
        says(held ? own::Shown::Held : stands ? own::Shown::NotRead : waits ? own::Shown::Starting : own::Shown::NotDrawn);
        own_theirs();
        theirs_shown(present);
        return false;
    }
    const bool early = draw && g_ready && !must && g_late.scenes && !steady();
    if (early || (draw && g_ready && !must && graph.left)) {   // the game's stays a little longer, with its markers
        now.view = picture;
        now.set = slot;
        drawn_only(now);
        if (early) {
            not_ready();
            g_wait_until = present + 2;
        } else {                             // ours is drawn, and the next graph's markers go into it
            own::g_settled.store(0);
            ++g_waited;
        }
        says(own::Shown::Starting);
        own_theirs();
        theirs_shown(present);
        return false;
    }
    const bool fresh = draw && g_ready;
    const own::Shown why = forbidden ? own::Shown::HiddenGround : after ? own::Shown::Late : !known ? own::why_none(scene)
                         : !shape ? own::Shown::OtherShape : !free ? own::Shown::Second : waits ? own::Shown::Starting : own::Shown::NotDrawn;
    if (!fresh && !stands) ++(held ? g_counts.held : older ? g_counts.older : picture ? g_counts.shown_again : left ? g_counts.left : g_counts.black);
    tex_ensure_current(t, f);
    tex_transition(t, f, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    own::Place::Target to;
    to.view = tex_attachment_view(t, graph.level, graph.layer, 1, graph.view_format);
    to.format = format;
    to.extent = e;
    to.width = half ? e.width / 2 : e.width;
    to.bt2020 = native_scene(scene, extras::hdr_state()) && own::Place::holds_highlights(format);
    to.linear = fresh ? now.linear : old && old->linear;
    to.wide = fresh ? now.wide : old && old->wide;
    to.gain = gain;
    if (picture ? !g_place.record(f.cb, slot, picture, to, !fresh) : !left && !g_place.clear(f.cb, to)) {
        if (fresh) {
            now.view = picture;
            drawn_only(now);
        }
        const bool empty = must && (protected_scene || !tex_has_content(t)) && g_place.clear(f.cb, to);
        if (empty) tex_mark_gpu_written(t);
        const bool later = own::orders_waiting();
        if (later) not_yet();
        else {
            ++g_counts.not_drawn;
            tell(g_place.no_memory() ? Trouble::Memory : Trouble::Place);
        }
        says(later ? own::Shown::Starting : own::Shown::NotDrawn);
        if (must) missed(graph, later ? own::Shown::Starting : own::Shown::NotDrawn, empty ? OwnInstead::Black : OwnInstead::Theirs);
        theirs_shown(present);
        own_theirs();
        g_wait_until = present + kWaitPresents;   // the next markers go into the game's scene as well
        return not_ready();
    }
    if (must && !fresh) missed(graph, why, older ? OwnInstead::Older : picture ? OwnInstead::Last : left ? OwnInstead::Theirs : OwnInstead::Black);
    if (fresh) {
        for (bool& logged : g_logged) logged = false;
        now.view = picture;
        now.set = slot;
        if (scene->world->sight && (graph.breaks != g_kept.of.breaks || scene->marks().any())) g_covered.discard();
        g_kept = g_last = now;
        if (scene->world->sight && graph.closed.load(std::memory_order_acquire) && graph.cover_frames && g_own.stats().hidden_ground)
            g_kept.sight = scene->world->sight;
        if (g_late.scenes) taken_over();
        if (no_canvas(present)) not_ready();   // the game's scene was left out, so the markers are missing this once. The next one is drawn
    }
    if (after) {                             // into the image that its frame had, whoever uses that by now. Nothing else is told by it
        says(own::Shown::Late);
        theirs_shown(present);
        tex_mark_gpu_written(t);
        return true;
    }
    says(left ? own::Shown::Left : !picture ? own::Shown::Black : older ? own::Shown::Older : fresh ? own::Shown::Ours : held ? own::Shown::Kept : stands ? own::Shown::StoodIn : own::Shown::Again);
    remember(f.serial, graph.frame);
    g_fit = fit;
    g_ours_at = graph.ours_at = present;
    g_ours_in = {t, graph.level, graph.layer};
    g_whole = to.width == e.width;
    g_missing = fresh && own::missing_objects(*scene->world, scene->characters.get());
    const bool fed = fresh && own_alone() && feed_framegen(f);
    g_counts.fed += fed;
    if (!fed && extras::framegen_requested()) {   // our last picture once more, black, half of each, or ours without a motion of its own
        extras::framegen_leave_out();
        ++g_counts.left_out;
    }
    fg_own_picture(t, e, fed);
    own::g_settled.store(must && !protected_scene && g_ready && present >= g_wait_until ? uint64_t{own::frame_number()} << 32 | graph.frame : 0);
    if (g_discarded.load()) says(own::Shown::Dropped);   // refused since then, by another thread perhaps, which did not find this frame if remember() came later
    if (g_discarded.load() || graph.breaks != own::g_breaks.load()) own::g_settled.store(0);
    if (must && g_debtor == &graph) g_debtor = nullptr;
    tex_mark_gpu_written(t);
    g_counts.ns += FrameLimiter::now_ns() - t0;
    ++g_counts.placed;
    g_counts.without_theirs += must;
    if (!must) ++g_counts.doubts[graph.doubt];
    if (fresh && (++g_frames == 1 || g_frames % 300 == 0)) {
        if (shape) report(*scene, e, to.format, g_frames == 1);
        if (g_frames > 1) {
            g_counts = {};
            g_skipped = {};
        }
    }
    if (std::exchange(own_place_throws_for_test, false)) throw std::bad_alloc();
    return true;
}

// The frame that is thrown away may be the one that a scene was left out for, so nothing counts on ours until it went in again.
void own_discard(uint64_t first, uint64_t last) {
    g_discarded.store(true);
    own::g_settled.store(0);
    std::lock_guard<std::mutex> lk(g_in_flight.mutex);
    for (const auto& s : g_in_flight.last)
        if (s.serial && s.serial >= first && s.serial <= last) own::shown(s.frame, own::Shown::Dropped);
}

void own_begin() {
    if (own::enabled() && own::view() != own::View::Game) begin();   // else when it is first wanted
}

void own_stop() {
    const std::lock_guard lk(g_start.mutex);
    g_start.stopped = true;
    // It ends between two of them: the one that is being made cannot be broken off. Only where the back end is really taken down, as in tests and in
    // --build-pipelines. A game that is closed or that lost its device ends its process (play::exit_process, device_lost) and waits for none of this.
    own::stop_pipelines(true);
    if (g_start.thread.joinable()) g_start.thread.join();
    own::end_orders();
}

void own_shutdown() {
    for (size_t i = 0; i < std::size(g_told); ++i) g_told[i] = g_logged[i] = false;
    g_open = {};
    g_late = {};
    g_steady = {};
    g_no_canvas = {};
    g_waited = 0;
    own::end_orders();
    g_marks.shutdown();
    g_place.shutdown();
    g_own.shutdown();
    own::close_pipelines();
    own::stop_pipelines(false);
    g_start.state = Start::Not;
    g_start.stopped = false;
    g_start.shorts = 0;
    g_start.again = 0;
    own::cannot_start(false);
    g_present = g_drawn_at = ~0ull;         // another back end counts from the start
    g_ours_at = g_theirs_at = ~0ull;
    g_new_at = 0;
    g_covered = {};
    not_ready();
    g_debtor = nullptr;
    g_wait_until = 0;
    g_fit = {};
    own::g_size_since.store(0);
    g_frames = 0;                           // the counts begin again too
    g_counts = {};
    g_skipped = {};
    lose_all();
    g_seen = {};
    g_go_back = {};
    {
        std::lock_guard<std::mutex> lk(g_in_flight.mutex);
        for (auto& s : g_in_flight.last) s = {};
    }
    for (uint64_t& s : g_serial) s = 0;
}

}  // namespace nxrt::nvn::be::gpu
