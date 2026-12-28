// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer in the NVN back end: the marks of nxrt/own_takeover.h as a command list holds them, and our picture in the game's.
#pragma once
#include <atomic>

#include "nvn_cmd.h"
#include "nvn_gpu_internal.h"
#include "nxrt/own_takeover.h"
#include "nxrt/render_status.h"
#include "own/own_final.h"

namespace nxrt::own {
enum class View : int;
struct GraphFrame {
    uint32_t frame = 0;                      // frame_number() when it was made
    uint32_t breaks = 0;                     // how often there had been an interruption (own::interrupted) by then
    // How far its recording is. Any thread.
    std::atomic<bool> read{false};           // scene_read
    std::atomic<bool> closed{false};         // graph_recorded: no mark comes any more
    std::atomic<const nvn::be::CmdList*> finished{nullptr}, place{nullptr};   // the recording that holds the last such mark, while it lives
    std::atomic<bool> refused{false}, forbidden{false};
    // What the place for our picture needs, for the render thread to see before it leaves anything out. Written while the graph is recorded, on that
    // thread, and read once it is closed.
    nvn::be::Ref<nvn::be::Texture> goal;     // the first colour target at the last Finished mark, by the pass's own commands
    nvn::TextureViewInfo goal_view = {};
    bool goal_has_view = false;
    uint32_t width = 0, height = 0;          // of the scene with the Place mark. 0: there is none to draw
    std::shared_ptr<const FrameScene> scene;       // that scene, for markers that come before it
    std::shared_ptr<Reading> reading;        // scene_promised: the three above and `read` are only known when it is over (own_settle)
    const nvn::be::CmdList* pass_list = nullptr;   // where the last SceneBegin or Finishing mark went
    size_t pass_at = 0;
    std::atomic<bool> uncalled{false};       // has a NotCalled mark: the game's scene is not in its commands, so every run of them gets our picture
    // The one run of the recordings that our picture belongs to: a mark counts the first time it is met (OwnMark::met). Render thread.
    uint64_t met_at = ~0ull;                 // the present in which its first mark was met. What comes later than that is not a part of its frame any more
    bool skipping = false;                   // a pass of its scene was left out: all are from then on, and the target must be written
    bool over = false;                       // Place was met
    bool marked = false;                     // without a scene of ours, or before one was known: the game may have drawn markers into its own, which our last picture would hide
    uint8_t doubt = 0;                       // OwnDoubt: why nothing was left out
    nvn::be::Ref<nvn::be::Texture> target;   // the finished 3D picture, as the last Finished mark found it bound
    uint32_t level = 0, layer = 0;
    VkFormat view_format = VK_FORMAT_UNDEFINED;
    uint64_t ours_at = ~0ull;                // the present in which it got our picture
};
}  // namespace nxrt::own

namespace nxrt::nvn::be {
struct OwnMark : Obj {
    OwnMark() : Obj(Kind::OwnMark) {}
    own::Mark mark = own::Mark::Finished;
    std::shared_ptr<own::GraphFrame> graph;
    std::shared_ptr<const own::FrameScene> scene;
    own::PassHabit* habit = nullptr;
    const CmdList* list = nullptr;           // that holds it
    bool met = false;                        // render thread. A recording that runs again is the game's alone: nothing is left out, nothing put in
    ~OwnMark() override {
        if (!graph) return;
        const CmdList* mine = list;
        if (mark == own::Mark::Finished) graph->finished.compare_exchange_strong(mine, nullptr);
        if (mark == own::Mark::Place) graph->place.compare_exchange_strong(mine, nullptr);
    }
};
struct P_OwnMark { OwnMark* mark; };   // held by the list
}  // namespace nxrt::nvn::be

namespace nxrt::nvn::be::gpu {
// Render thread, outside a render pass, all earlier writes ordered: draws the scene and puts the picture into the graph's target. The caller
// must order what follows after a colour attachment write and take all command buffer state as lost. False: the game's picture is unchanged.
bool own_place(Frame& f, own::GraphFrame& graph, const own::FrameScene* scene, float gain);
// Compute results that only the pool copy has stay there over a pass of ours ([gfx] own_results_stay).
bool own_results_stay();
// Not for now: one of our shapes was such a result and could not be read there. Render thread.
bool own_results_go_back();
// Waits for a scene that is still being read, and says then what the graph is. Before anything else is asked about the graph. Nothing is done while the
// game still records it, but for the Place mark: that one comes when the scene is long promised.
void own_settle(own::GraphFrame& graph, bool at_place);
// Whether the graph's Finished and Place marks are still to come. Later: all of it is recorded, and they are in a recording that is not submitted yet
// (the game submits a frame in several parts). No: also while the graph is still being recorded, when nobody can know.
enum class OwnAhead { Yes, Later, No };
enum class OwnDoubt : uint8_t { None, Ahead, Refused, Scene, Target, Before, Count };   // Before: ours did not go in the last time, or not long ago
struct OwnGoal { Texture* texture = nullptr; uint32_t level = 0, layer = 0; VkFormat view_format = VK_FORMAT_UNDEFINED; };
// A pass of the graph's scene comes up, and our picture could go in now. True: its work is left out, because all that our picture needs is there: the
// graph is recorded to its end with both marks, there is a scene to draw, and the target is one like the last that our picture went into.
bool own_may_skip(own::GraphFrame& graph, OwnAhead ahead, const OwnGoal& goal);
// Render thread, with each mark that is met: whether the frame that the graph was made for is over. Its scene is not drawn then, and it takes no turn
// away from the frame that is being made. If a part of its own scene was left out, it gets our last picture.
bool own_late(own::GraphFrame& graph);
// Render thread: its place was met, and the game's picture stays.
void own_theirs();
// Render thread: a recording whose marks were met before runs again and has a Finished or Place mark. target: what is bound there, null: nothing.
void own_repeated(const own::GraphFrame& graph, const Texture* target, uint32_t level, uint32_t layer);
// Our picture is all there is of a scene in the present that is being made: only then do its depth and motion fit what is shown.
bool own_alone();
render_status::Scene scene_status(own::Shown shown, own::View view, const char* problem, bool whole);
render_status::Scene own_status(uint32_t frame);   // render thread, at present, after any draws over ours
// Markers: a pass of the game that draws some into its scene comes up, or is over. Our scene is drawn before the first one of a frame, and they go into
// it, by its depth. Then they are not in the game's picture any more, so that happens only when ours is as good as certain to be shown.
struct OwnCanvas {                           // takes the place of the game's scene as the target of its draws. In attachment layouts
    VkImageView color = VK_NULL_HANDLE, depth = VK_NULL_HANDLE;
    VkImageView motion = VK_NULL_HANDLE;     // for the game's motion picture (RG16F, as ours). Null: what it draws there is not needed
    VkImageView numbers = VK_NULL_HANDLE;    // for its picture of material numbers (RGBA8), in the same way
    VkFormat color_format = VK_FORMAT_UNDEFINED, depth_format = VK_FORMAT_UNDEFINED;
    VkExtent2D extent = {};
    uint32_t width = 0, height = 0;          // the game's scene, in its own pixels
    float scale = 1;                         // ours over the game's. Never 1: that would stand for "not scaled"
    float shift[2] = {};                     // in our pixels: the game's camera to ours
};
bool own_canvas_wanted(const own::GraphFrame& graph, OwnAhead ahead, const OwnGoal& goal);
// Asked when a pass has markers and ours is wanted: there was no memory for the pictures that they need, and it is not time to try again. They go into the
// game's scene, and its picture stays.
bool own_canvas_waits();
// Whether the end of the graph, where our picture goes in, is still to come. No also while the graph may still be recorded.
OwnAhead own_ahead(const own::GraphFrame& graph);
// What its recording says about the finished picture. ahead: own_ahead's answer, asked before this one. After a no it is not read: the game's thread may be
// writing it.
OwnGoal own_goal(const own::GraphFrame& graph, OwnAhead ahead);
extern bool own_marks_throw_for_test;      // the next marker pass that goes into our scene fails right after its start
bool own_mask_held_for_test();              // a picture of where people are is kept that was left empty for the markers
void own_spend_uploads_for_test();
int own_geometry_checks_for_test(const std::shared_ptr<const own::FrameScene>& scene);
extern bool own_place_throws_for_test;     // the next picture of ours that goes in is thrown away with its whole submission
extern bool own_no_slot_for_test;          // the next turn finds the graphics card not proven to be done, as after a failed submission
extern bool own_turns_for_all_for_test;    // markers get our scene in another graph's turn too
// As own_place: outside a render pass, all command buffer state is lost. over: for those over what is in the air. Null: the game's draws go where they
// went. Good until the next call here or of own_place. people: the game's picture of where people are, when it was left out in this frame: it gets ours.
// whose: the graph that left it out, only compared. Another one than this has other people: ours is not drawn then.
const OwnCanvas* own_canvas(Frame& f, own::GraphFrame& graph, const OwnGoal& goal, bool over, const OwnGoal& people, const own::GraphFrame* whose);
void own_not_called(own::GraphFrame& graph);   // the NotCalled mark, met before Place
void own_discard(uint64_t first, uint64_t last);   // the submissions with these serials never run, or not all of them. Any thread
// Our renderer starts on a thread of its own, since its pipelines can take seconds when the driver has not seen them before. Until it is ready the game's
// picture stays. own_begin: the back end is up. own_stop: it goes down, so a start that still runs is broken off. Before the device waits to be idle.
void own_begin();
void own_stop();
void own_shutdown();   // the device must be idle
// The form in which our picture goes into a target of this format, by what the game and the display do with it.
own::Output own_output(VkFormat target, const own::FrameScene* scene);

// Work left out of the game's scene, and textures brought up to date for ours, since the last log line.
struct OwnSkipped {
    uint32_t passes = 0, draws = 0, dispatches = 0, clears = 0, copies = 0, others = 0;   // others: upscaler runs
    uint32_t drawn_passes = 0;               // passes with something in them that is not known, or that others may read: drawn
    uint32_t again = 0;                      // marks of recordings that ran a second time
    uint64_t ns = 0;                         // spent on finding out what stays
    uint32_t textures = 0, textures_waiting = 0;
    uint32_t textures_asked = 0, textures_known = 0;   // which texture a number stands for, and answered from the last picture (replay_handle_image)
    uint64_t texture_ns = 0;
};
OwnSkipped& own_skipped();
// How many things all the game's scenes held that were left out. They stand for the draws that are missing in its count. Render thread.
uint64_t own_things_left_out();

// The last graph whose passes were not called and that got no new picture of ours: why, and what was up instead. For tests.
enum class OwnInstead : uint8_t { Last, Black, Theirs, Older };
struct OwnMissed {
    own::Shown why = own::Shown::Nothing;
    OwnInstead instead = OwnInstead::Last;
    uint32_t times = 0;
};
const OwnMissed& own_missed();
}  // namespace nxrt::nvn::be::gpu
