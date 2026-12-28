// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: marks in the game's command stream, so that our picture takes the place of the game's scene picture where the menus
// start to be drawn on it. The game's side knows which pass is being recorded (ObeliskChamber_own_passes.cpp) and puts the marks there. The
// render thread meets them at the same point of the frame (nvn_replay.cpp, nvn_own.cpp). A mark costs the game no command memory.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

namespace nxrt::own {

// A scene may replace the game picture only within two percent of the target aspect ratio.
inline bool same_shape(uint32_t width, uint32_t height, uint32_t output_w, uint32_t output_h) {
    const int64_t a = int64_t{width} * output_h, b = int64_t{height} * output_w;
    return a > 0 && b > 0 && std::llabs(a - b) * 50 <= b;
}

struct FrameScene;
struct Reading;

enum class Mark : uint32_t {
    SceneBegin,  // [gfx] own_renderer_only: a pass that only makes the game's 3D scene starts. The render thread may leave out its work ...
    SceneEnd,    // ... up to this mark in the same recording
    Finished,    // a pass that writes the finished 3D picture is over: its first colour target is that picture (the last such mark counts)
    Place,       // the menus come next: our picture of the scene goes over the finished one
    NotCalled,   // [gfx] own_renderer_only: the game's code for passes of its scene is not called for this graph. It gets a picture of ours in
                 // any case: this scene's, else our last one
    Finishing,   // a pass that writes the finished 3D picture starts. Only put_mark uses it: nothing goes into the recording
    Marks,       // a pass starts that draws markers into the 3D scene: cells, cursors, health bars. They go into ours, if it takes the scene's place
    MarksOver,   // the same, for those that lie over what is in the air
    MarksEnd,    // ... up to this mark in the same recording
};

// What the render thread sees of one of the game's passes while its work is left out. That a pass only draws is read in its code (Kind::Draws); this is the
// alarm for what was overlooked there. Static storage: marks point to it.
struct PassHabit {
    std::atomic<bool> more{false};       // once something else than settings was left of it, or it could not be followed: it is always called from then on
    bool blank = false;                  // a marker that is drawn all the same looks at what it makes: left out, it leaves its first target cleared to zero
};

// What the marks of one frame's render graph have in common. The game's side only makes it and passes it on.
struct GraphFrame;
std::shared_ptr<GraphFrame> new_graph_frame();
void scene_read(GraphFrame& graph);   // this graph's scene is ours to draw: from now on its passes may be left out. Any thread
// The same for a scene that another thread still reads (nxrt/own_reading.h). The render thread waits for it at the graph's first mark, and only then knows whether
// it was read. The Place mark gets the Reading's scene. Null: taken back. On the thread that records the graph, before its recording is over.
void scene_promised(GraphFrame& graph, std::shared_ptr<Reading> reading);
void graph_recorded(GraphFrame& graph);   // its recording is over: a mark that is not there does not come. Any thread
// It turned out not to be ours: it keeps the game's scene and picture, unless a part of its scene was already left out. Any thread. The game submits
// nothing of a frame before all of it is recorded, so up to then this always comes in time.
void refuse(GraphFrame& graph);
// ... and there is no scene of the game's to go back to, while ours would show what the player must not see: black. Any thread.
void forbid(GraphFrame& graph);

// Appends a mark to the NVNcommandBuffer at the guest address `command`, on the thread that records it. scene is for Place (null: it is
// lost). False: there is no
// recording to put it in, nothing was changed.
// habit: for SceneBegin, the pass's.
bool put_mark(uint64_t command, Mark mark, const std::shared_ptr<GraphFrame>& graph, std::shared_ptr<const FrameScene> scene = nullptr, PassHabit* habit = nullptr);

// The game's scene has been left out and ours drawn in its place, up to the last frame that the render thread finished, and that is still wanted. Any thread.
bool scene_unneeded();
// ... and that was the scene of a graph that began in this frame of the game's (frame_number) or a later one.
bool scene_unneeded_since(uint32_t frame);
// The game shows something else than a scene with our picture: a film, a menu of its own, its own scene. What ours showed before that says nothing about the
// next scene, so it is not shown again, and the game's scene is drawn until ours went in once more. Any thread.
void interrupted();
uint32_t frame_number();   // the game's presents so far, while own_renderer is on. Any thread
void frame_asked();        // the game presents

// Whose picture of the 3D scene a frame of the game shows, and why not ours (own_shown.cpp). Of all that is said about a frame the last one in this list
// counts: the game's side says what it finds while it records, the render thread what comes of it.
enum class Shown : uint8_t {
    Nothing,        // no render graph ran: a film, loading
    No3D,           // a graph without a 3D scene: a menu
    NoPlace,        // a 3D scene that ends in no picture that menus go over
    Marked,         // the Place mark is recorded. Nothing after it: the render thread never came by
    Refused,        // taken back (refuse)
    Held,           // the game shows the picture that it kept of its last scene, and that one was not ours
    Empty,          // its 3D scene was read, and there is nothing in it: behind a title card, say
    Unsure,         // nothing solid is in it, and not all of what is there could be read (own::open_view)
    NotRead,        // no world of its 3D scene was read
    NoRecording,    // the marks found no command recording
    Unreadable,     // the graph could not be read
    Changed,        // it changed while it ran, or was left before its end
    AfterFinished,  // a pass works on the finished picture before ours could go in
    HiddenGround,   // the game has to cover hidden ground in this view
    Views,          // more than one view of a 3D scene in the frame
    CannotGoIn,     // transform feedback runs where our pass would go
    NoTarget,       // the game's finished picture is nothing that we can draw into
    OtherShape,     // it has another shape than the scene was seen in
    Late,           // the place for ours came when the frame had been presented
    Second,         // the frame had one of ours already
    Starting,       // our renderer, or a pipeline that this scene needs, is not ready yet
    NotDrawn,       // drawing ours failed
    // From here on the game's picture was not the one shown:
    Black,          // its scene was left out, ours failed, there was no picture of ours, and the game's image had never held anything
    Left,           // ... the image keeps what it held from before
    Older,          // ... or a picture of ours from before a cut, a film or a gap went in
    Again,          // ... or our last picture went in once more
    StoodIn,        // its scene could not be read, and our last picture went in for it
    Kept,           // the game shows the picture that it kept of its last scene, and we show ours of it
    Ours,
    // ... and what is found after ours went in:
    Covered,        // the game drew its scene over it
    Dropped,        // the commands with it were thrown away
    Count
};
Shown why_none(const FrameScene* scene);  // of a scene without a world
void shown(uint32_t frame, Shown what);   // any thread. frame: frame_number() while its graph was recorded
Shown shown_in(uint32_t frame);           // of the last frames
const char* shown_name(Shown what);
// [gfx] own_mark_key (gfx/own/own_mark.h): a mark is being made. While it is, frames are said to be Held, No3D or NotRead in the game's view too.
namespace detail {
extern std::atomic<bool> g_marking;
}
inline bool marking() { return detail::g_marking.load(std::memory_order_acquire); }   // all that the key costs without a mark
// The files that say what stands in the place that the game shows, as it names them. Any thread. Null: nobody can tell.
extern std::atomic<std::vector<std::string> (*)()> where;
// Counts the frame that is old enough for the render thread to be done with it, and tells the log: who was shown every 300 frames, and each change.
// Only frame_asked calls it.
void count_shown(uint32_t frame);

}  // namespace nxrt::own
