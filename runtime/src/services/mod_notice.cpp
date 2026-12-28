// SPDX-License-Identifier: GPL-3.0-or-later
// Host-owned notification queue behind NxModApi::notice and nxp.notice.
//
// Design constraints (docs/MOD_INTERFACES.md):
// - post() may run on any thread and never calls into the renderer or mod code;
// - text is copied and sanitised before the call returns, never retained;
// - the queue is bounded and each mod is limited, so one mod cannot flood the
//   overlay indefinitely;
// - the render thread polls, and only polls, advance time. A paused menu or a
//   stalled renderer does not expire notices in the background.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include "nxrt/mod_notice.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace nxrt::modnotice {
namespace {

struct Entry {
    uint64_t id = 0;
    std::string owner;
    int level = kLevelInfo;
    std::string text;
    int duplicates = 1;
    double duration = 4.0;
    double elapsed = 0.0;
};

struct State {
    std::mutex mu;
    bool accepting = true;
    uint64_t next_id = 1;
    bool has_active = false;
    Entry active;
    View comparison;
    std::deque<Entry> queue;
    Stats stats;
};

State& state() {
    // Process-lifetime, like the other host services: a late worker thread can
    // call post() without touching a destroyed object. shutdown() clears all
    // owned strings and stops accepting.
    static State* s = [] {
        auto* made = new State;
        // Runs before static destruction; late worker threads only reach the
        // heap state and see accepting == false.
        std::atexit([] { shutdown(); });
        return made;
    }();
    return *s;
}

int normalized_level(int level) {
    if (level < 0 || level > kLevelSuccess) return kLevelInfo;
    return level;
}

// Display priority (lower first): error, warning, info and success together,
// then debug. Success has its own style but is not less important than info.
int priority_of(int level) {
    switch (level) {
    case kLevelError: return 0;
    case kLevelWarning: return 1;
    case kLevelDebug: return 3;
    case kLevelSuccess: return 2;
    case kLevelInfo:
    default: return 2;
    }
}

// Append one code point if it still fits, reserving room for an ellipsis when
// truncation happens later.
void append_codepoint(std::string& out, uint32_t cp, size_t room_guard) {
    char buf[4];
    size_t n = 0;
    if (cp <= 0x7F) {
        buf[0] = static_cast<char>(cp);
        n = 1;
    } else if (cp <= 0x7FF) {
        buf[0] = static_cast<char>(0xC0 | (cp >> 6));
        buf[1] = static_cast<char>(0x80 | (cp & 0x3F));
        n = 2;
    } else if (cp <= 0xFFFF) {
        buf[0] = static_cast<char>(0xE0 | (cp >> 12));
        buf[1] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = static_cast<char>(0x80 | (cp & 0x3F));
        n = 3;
    } else {
        buf[0] = static_cast<char>(0xF0 | (cp >> 18));
        buf[1] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
        buf[2] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        buf[3] = static_cast<char>(0x80 | (cp & 0x3F));
        n = 4;
    }
    if (out.size() + n > kMaxTextBytes - room_guard) return;
    out.append(buf, n);
}

// Normalises UTF-8 and control characters. Keeps at most kMaxLines lines and
// kMaxTextBytes bytes, truncating on a code point boundary with an ellipsis.
std::string normalize_text(const char* text) {
    if (!text) return {};
    const auto* s = reinterpret_cast<const unsigned char*>(text);
    size_t len = 0;
    while (len < 4096 && s[len]) ++len;   // bound the scan of arbitrary input

    std::string out;
    out.reserve(std::min<size_t>(len, kMaxTextBytes));
    int lines = 1;
    bool truncated = false;

    for (size_t i = 0; i < len && !truncated;) {
        const unsigned char b = s[i];
        uint32_t cp = 0;
        size_t n = 0;
        if (b < 0x80) {
            cp = b;
            n = 1;
        } else if ((b & 0xE0) == 0xC0) {
            cp = b & 0x1F;
            n = 2;
        } else if ((b & 0xF0) == 0xE0) {
            cp = b & 0x0F;
            n = 3;
        } else if ((b & 0xF8) == 0xF0) {
            cp = b & 0x07;
            n = 4;
        } else {
            ++i;
            continue;
        }
        if (i + n > len) {
            ++i;
            continue;
        }
        bool valid = true;
        for (size_t k = 1; k < n; ++k) {
            if ((s[i + k] & 0xC0) != 0x80) {
                valid = false;
                break;
            }
            cp = (cp << 6) | (s[i + k] & 0x3F);
        }
        const uint32_t min_cp = n == 2 ? 0x80 : n == 3 ? 0x800 : n == 4 ? 0x10000 : 0;
        if (!valid || cp < min_cp || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
            ++i;
            continue;
        }
        i += n;

        if (cp == '\r') continue;
        if (cp == '\n') {
            if (lines >= kMaxLines) {
                cp = ' ';
            } else {
                while (!out.empty() && out.back() == ' ') out.pop_back();
                if (out.empty()) continue;
                out += '\n';
                ++lines;
                continue;
            }
        }
        if (cp == '\t') cp = ' ';
        if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) continue;
        if (cp >= 0x202A && cp <= 0x202E) continue;   // bidirectional overrides
        if (cp >= 0x2066 && cp <= 0x2069) continue;   // isolate controls
        if (cp == ' ') {
            if (out.empty() || out.back() == ' ' || out.back() == '\n') continue;
        }
        const size_t before = out.size();
        append_codepoint(out, cp, 3);   // reserve 3 bytes for a possible ellipsis
        if (out.size() == before) {
            truncated = true;
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '\n')) out.pop_back();
    if (out.empty()) return {};
    if (truncated) {
        // append_codepoint reserved three bytes, so this always fits.
        out += "\xE2\x80\xA6";
    }
    return out;
}

void activate_next_locked(State& s) {
    if (s.has_active || s.queue.empty()) return;
    // Highest priority first (lower numeric level), FIFO within one level.
    auto best = s.queue.begin();
    for (auto it = s.queue.begin(); it != s.queue.end(); ++it) {
        if (priority_of(it->level) < priority_of(best->level)) best = it;
    }
    s.active = std::move(*best);
    s.queue.erase(best);
    s.active.elapsed = 0.0;
    s.has_active = true;
}

bool same_message(const Entry& e, const char* owner, int level, const std::string& text) {
    return e.level == level && e.owner == owner && e.text == text;
}

uint32_t pending_for_owner_locked(const State& s, const std::string& owner) {
    uint32_t count = (s.has_active && s.active.owner == owner) ? 1u : 0u;
    count += static_cast<uint32_t>(std::count_if(s.queue.begin(), s.queue.end(),
                                                 [&](const Entry& e) { return e.owner == owner; }));
    return count;
}

uint32_t pending_total_locked(const State& s) {
    return static_cast<uint32_t>(s.queue.size()) + (s.has_active ? 1u : 0u);
}

// Drop one queued entry to make room. Prefers the lowest priority (largest
// numeric level), and among equals the oldest. Returns false when empty.
bool drop_worst_queued_locked(State& s, int admit_level) {
    if (s.queue.empty()) return false;
    auto best = s.queue.end();
    for (auto it = s.queue.begin(); it != s.queue.end(); ++it) {
        // Do not throw away another error just to admit a lower-priority notice.
        if (it->level == kLevelError && admit_level != kLevelError) continue;
        if (best == s.queue.end() || priority_of(it->level) > priority_of(best->level)) best = it;
    }
    if (best == s.queue.end()) {
        // Every queued item is an error. Keep only the newest when admitting a
        // non-error; for an error at capacity drop the oldest error (bounded).
        if (admit_level != kLevelError) return false;
        s.queue.pop_front();
        return true;
    }
    s.queue.erase(best);
    return true;
}

void enqueue_or_drop_locked(State& s, Entry e) {
    // Per-mod limit (the active notice counts too): drop this mod's oldest
    // queued non-error first when the new notice is an error, else refuse.
    if (pending_for_owner_locked(s, e.owner) >= kMaxPendingPerOwner) {
        bool dropped = false;
        if (e.level == kLevelError) {
            for (auto it = s.queue.begin(); it != s.queue.end(); ++it) {
                if (it->owner == e.owner && it->level != kLevelError) {
                    s.queue.erase(it);
                    dropped = true;
                    break;
                }
            }
        }
        if (!dropped) {
            ++s.stats.dropped_flood;
            return;
        }
    }
    if (pending_total_locked(s) >= kMaxPending) {
        if (e.level != kLevelError || !drop_worst_queued_locked(s, e.level)) {
            ++s.stats.dropped_flood;
            return;
        }
    }
    s.queue.push_back(std::move(e));
    ++s.stats.posted;
}

}  // namespace

double level_duration_seconds(int level) {
    switch (normalized_level(level)) {
    case kLevelError: return 8.0;
    case kLevelWarning: return 6.0;
    case kLevelDebug: return 3.0;
    case kLevelSuccess: return 4.0;
    case kLevelInfo:
    default: return 4.0;
    }
}

void post(const char* owner, int level, const char* text) {
    const std::string clean = normalize_text(text);
    if (clean.empty()) return;
    const std::string who = owner && *owner ? std::string(owner) : std::string("?");
    const int lvl = normalized_level(level);
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (!s.accepting) {
        ++s.stats.dropped_shutdown;
        return;
    }

    // Coalesce an identical message already showing or queued. It counts the
    // repeats and keeps its place and remaining lifetime: a mod repeating one
    // message can never pin a notice on screen forever.
    if (s.has_active && same_message(s.active, who.c_str(), lvl, clean)) {
        if (s.active.duplicates < 99) ++s.active.duplicates;
        ++s.stats.coalesced;
        return;
    }
    for (Entry& q : s.queue) {
        if (same_message(q, who.c_str(), lvl, clean)) {
            if (q.duplicates < 99) ++q.duplicates;
            ++s.stats.coalesced;
            return;
        }
    }

    Entry e;
    e.id = s.next_id++;
    e.owner = who;
    e.level = lvl;
    e.text = clean;
    e.duration = level_duration_seconds(lvl);
    e.elapsed = 0.0;

    // An error takes precedence over a lower-priority notice that is showing.
    // The old notice goes back to the front of the queue with the time it had
    // left, so preemption does not lose it.
    if (lvl == kLevelError && s.has_active && priority_of(s.active.level) > priority_of(lvl)) {
        const double left = std::max(0.0, s.active.duration - s.active.elapsed);
        if (left > 0.2) {
            // Admission checks first: if the queue cannot accept the error
            // (both total and per-owner caps include the new active notice and
            // the preempted one returning to the queue), leave the current
            // notice alone rather than overfilling or dropping it.
            if (pending_for_owner_locked(s, e.owner) >= kMaxPendingPerOwner) {
                auto own = std::find_if(s.queue.begin(), s.queue.end(),
                                        [&](const Entry& q) { return q.owner == e.owner && q.level != kLevelError; });
                if (own != s.queue.end()) s.queue.erase(own);
            }
            const bool owner_room = pending_for_owner_locked(s, e.owner) < kMaxPendingPerOwner;
            if (owner_room) {
                while (static_cast<uint32_t>(s.queue.size()) + 2u > kMaxPending &&
                       drop_worst_queued_locked(s, lvl)) {
                }
                if (static_cast<uint32_t>(s.queue.size()) + 2u <= kMaxPending) {
                    Entry old = std::move(s.active);
                    old.duration = std::max(0.2, left);
                    old.elapsed = 0.0;
                    s.queue.push_front(std::move(old));
                    s.active = std::move(e);
                    s.has_active = true;
                    ++s.stats.posted;
                    ++s.stats.preempted;
                    return;
                }
            }
        }
    }
    enqueue_or_drop_locked(s, std::move(e));
}

void show_comparison(const std::string& text) {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.accepting) s.comparison = {s.next_id++, kLevelInfo, 1, 0.0, 2.0, text, kHostOwner};
}

bool poll(double dt_seconds, View& view) {
    if (!std::isfinite(dt_seconds) || dt_seconds < 0.0) dt_seconds = 0.0;
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    if (s.comparison.id) {
        s.comparison.elapsed += dt_seconds;
        if (s.comparison.elapsed < s.comparison.duration) {
            if (view.id != s.comparison.id) view = s.comparison;
            view.elapsed = s.comparison.elapsed;
            return true;
        }
        s.comparison = {};
    }
    double left = dt_seconds;
    int guard = 0;
    while (guard++ < 256) {
        if (!s.has_active) {
            if (s.queue.empty()) break;
            activate_next_locked(s);
        }
        if (!s.has_active) break;
        const double step = std::min(left, std::max(0.0, s.active.duration - s.active.elapsed));
        s.active.elapsed += step;
        left -= step;
        if (s.active.elapsed + 1e-9 < s.active.duration) break;
        ++s.stats.expired;
        s.has_active = false;
        s.active = Entry{};
        // If more time remains, start/expire the next notice too. With no time
        // left, activate the next queued entry at elapsed 0 so the next frame
        // shows it without an empty gap.
        if (left <= 1e-9) {
            activate_next_locked(s);
            break;
        }
    }
    if (!s.has_active) {
        view.id = 0;
        view.elapsed = 0.0;
        view.duration = 0.0;
        view.duplicates = 1;
        return false;
    }
    if (view.id != s.active.id) {
        view.id = s.active.id;
        view.text = s.active.text;
        view.owner = s.active.owner;
    }
    view.level = s.active.level;
    view.duplicates = s.active.duplicates;
    view.elapsed = s.active.elapsed;
    view.duration = s.active.duration;
    return true;
}

void release_owner(const std::string& owner) {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    std::erase_if(s.queue, [&](const Entry& e) { return e.owner == owner; });
    if (s.has_active && s.active.owner == owner) {
        s.has_active = false;
        s.active = Entry{};
    }
}

void shutdown() {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    s.accepting = false;
    s.comparison = {};
    s.queue.clear();
    s.queue.shrink_to_fit();
    s.has_active = false;
    s.active = Entry{};
}

bool accepting() {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.accepting;
}

std::vector<EntrySnapshot> entries_for_tests() {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    std::vector<EntrySnapshot> out;
    if (s.has_active) {
        out.push_back({s.active.id, s.active.owner, s.active.level, s.active.text, s.active.duplicates,
                       std::max(0.0, s.active.duration - s.active.elapsed), true});
    }
    for (const Entry& e : s.queue) {
        out.push_back({e.id, e.owner, e.level, e.text, e.duplicates, std::max(0.0, e.duration - e.elapsed), false});
    }
    return out;
}

Stats stats_for_tests() {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    return s.stats;
}

void reset_for_tests() {
    State& s = state();
    std::lock_guard<std::mutex> lk(s.mu);
    s.accepting = true;
    s.comparison = {};
    s.next_id = 1;
    s.has_active = false;
    s.active = Entry{};
    s.queue.clear();
    s.stats = Stats{};
}

}  // namespace nxrt::modnotice
