// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_reading_thread: a scene of the game is read by a thread of ours while the game goes on. The game changes nothing of it before its next frame, so
// the reading must be over when the game's draw step ends. The render thread waits for it before it does anything for that scene's graph.
#pragma once
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <string>

#include "nxrt/own_scene.h"

namespace nxrt::own {

// Check: [gfx] own_reading_check, every scene is read by the game's thread, which counts, and once more by ours. Written by configure() before the game
// starts and never again (what was given to the thread is waited for by this mode), so it is a plain variable: without our renderer, looking at it is all that the thread costs.
enum class ReadingMode : uint8_t { Off, Check, Thread };
namespace detail {
extern ReadingMode g_reading_mode;
extern bool g_draw_step_log;
}
inline ReadingMode reading_mode() { return detail::g_reading_mode; }

// One scene that is being read, or was. Nobody but the reader looks at `scene` before wait() returned.
struct Reading {
    FrameScene scene;                     // without a world: it could not be read, or there is nothing in it
    std::atomic<bool> over{false};
    std::atomic<const char*> at{"its start"};   // which part of the reading, for the log when it does not end. Text that stays
    void wait();                          // render thread
};
using ReadingWork = std::function<void(Reading&)>;

// Starts `read` on the thread that reads. What it publishes (own::publish) goes into the Reading. One is read after the other. Null: it could not be started,
// and nothing waits for it. after: the scene was read before and this one is only compared with it. It runs there once the reading is over; nothing waits for
// it but the next reading and stop_readings. It must not look at the game's memory. Whatever either of them throws, the reading is over then: it is lost.
std::shared_ptr<Reading> start_reading(ReadingWork read, std::function<void(const FrameScene&)> after = {});

// Something that the render thread needs a little later, done meanwhile by the thread that reads: it has nothing to do while a picture is recorded.
class Beside {
public:
    Beside() = default;
    ~Beside() { leave(); }                // what has begun is waited for, what has not is not done
    Beside(const Beside&) = delete;
    Beside& operator=(const Beside&) = delete;
    // False: that thread is not there, or has something to do, or this one has given something already. Then nothing of it is done here.
    bool give(std::function<void()> work);
    // After give: returns when it is done. What the thread has not begun yet is done here, now. Throws what it threw. True: the thread did it.
    bool finish();
    bool waits() const { return at_.load(std::memory_order_relaxed) == kGiven; }   // it has not begun

private:
    friend struct ReadingLine;
    enum : uint8_t { kNothing, kGiven, kBegun, kOver };
    bool leave() noexcept;                // true: it had not begun, and never will

    std::function<void()> work_;
    std::exception_ptr thrown_;
    std::atomic<uint8_t> at_{kNothing};
};

// Waits for all that was started, however long it takes, and makes nothing when nothing was. frame_over: the game's draw step ends. Otherwise another picture of the same frame begins.
void finish_readings(bool frame_over);
// Ends the thread with what it is at, the comparison too. What has not begun is not read. The next start_reading makes a new one. Called when the game's own
// program has returned. Closing the window does not come here: it ends the process with all its threads at once (play.cpp, exit_process), so nothing goes on
// that could read or be waited for, and a reading that hangs cannot keep the window open.
void stop_readings();
// A line of the log where nothing may be thrown: without memory for it, it is left out.
template<class F> void say_quietly(F say) noexcept {
    try { say(); } catch (...) {}
}
extern std::chrono::milliseconds reading_hangs_after;   // from then on the log says what the thread is at when somebody waits for it
extern void (*reading_start_for_test)(const char* step);   // called where start_reading can fail: "line" (once), "thread", "queue"
extern void (*reading_waits_for_test)(const char* who);    // called by who is about to wait for the thread, which cannot end a reading before the wait has begun

// [gfx] own_draw_step_log: how long the game's draw step takes on its thread, from its picture for the window to the end of its present.
inline bool draw_step_logged() { return detail::g_draw_step_log; }
void draw_step(bool ends);

// How many things of two readings of the same scene are not the same, number by number. where: their names, the first of each kind with its place in the list.
uint32_t differences(const FrameScene& a, const FrameScene& b, std::string& where);
// For the log's line about the readings: a scene was compared, or could not be given to the thread.
void reading_compared(uint32_t different);
void reading_not_given();

}  // namespace nxrt::own
