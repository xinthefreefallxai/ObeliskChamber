// SPDX-License-Identifier: GPL-3.0-or-later
// Host-owned player notifications (NxModApi v7 `notice`). A code mod submits
// text from any thread; this module copies it, bounds the queue and leaves all
// rendering and timing to the host overlay.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::modnotice {

// Severity values shared with NxModApi::notice. 0..3 match the log levels;
// 4 is the optional success style. Unknown values are shown as information.
inline constexpr int kLevelError = 0;
inline constexpr int kLevelWarning = 1;
inline constexpr int kLevelInfo = 2;
inline constexpr int kLevelDebug = 3;
inline constexpr int kLevelSuccess = 4;

inline constexpr uint32_t kMaxTextBytes = 512;
inline constexpr int kMaxLines = 4;
inline constexpr uint32_t kMaxPending = 32;
inline constexpr uint32_t kMaxPendingPerOwner = 8;

// Seconds a notice stays on screen. Host-defined, not mod-configurable.
double level_duration_seconds(int level);

// Copies and sanitises `text`, then queues it. Thread-safe. `owner` is the
// submitting mod (or "nxp" for the NXP bridge); it is copied too. Never keeps
// a caller pointer. Calls after shutdown() are ignored safely.
void post(const char* owner, int level, const char* text);

// A view change replaces the previous comparison immediately, leaving other notices queued.
void show_comparison(const std::string& text);

// The render thread's view. Poll advances the active notice by dt_seconds
// (clamped below zero/NaN), expires finished notices and activates the highest
// priority queued one. `view.text` is filled when the active id changes, so a
// steady frame reuses the cached string without an allocation. Returns false
// and sets view.id = 0 when nothing is showing.
struct View {
    uint64_t id = 0;
    int level = kLevelInfo;
    int duplicates = 1;
    double elapsed = 0.0;
    double duration = 0.0;
    std::string text;
    std::string owner;   // who posted it (filled with text); the runtime's own notices use kHostOwner
};

// The owner name of the runtime's own notices (the screenshot key's "saved"), which the overlay leaves out of screenshots.
inline constexpr const char* kHostOwner = "ObeliskChamber";
bool poll(double dt_seconds, View& view);

// A mod declined or unloaded: drop everything it queued and anything of its
// that is active. Thread-safe.
void release_owner(const std::string& owner);

// Host shutdown: stop accepting submissions and release queued text. Late
// calls from worker threads are safe no-ops.
void shutdown();
bool accepting();

// Test seams. reset_for_tests restores the accepting state, clears the queue
// and resets counters and ids.
struct EntrySnapshot {
    uint64_t id = 0;
    std::string owner;
    int level = kLevelInfo;
    std::string text;
    int duplicates = 1;
    double remaining = 0.0;
    bool active = false;
};
std::vector<EntrySnapshot> entries_for_tests();
struct Stats {
    uint64_t posted = 0;          // accepted into the queue or active slot
    uint64_t coalesced = 0;       // duplicate submissions folded into an entry
    uint64_t dropped_flood = 0;   // refused because the queue was full
    uint64_t dropped_shutdown = 0;
    uint64_t expired = 0;         // notices that finished showing
    uint64_t preempted = 0;       // errors that took over from a lower level
};
Stats stats_for_tests();
void reset_for_tests();

}  // namespace nxrt::modnotice
