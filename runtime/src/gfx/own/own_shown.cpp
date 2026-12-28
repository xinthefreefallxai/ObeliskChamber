// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: whose picture of the 3D scene each frame shows, and why it is not ours (Shown in nxrt/own_takeover.h). Without this a place of the
// game where ours never goes in looks as if it did: the view says "own" and nothing else says anything.
#include <array>
#include <atomic>
#include <mutex>
#include <string>

#include "nxrt/log.h"
#include "nxrt/own_scene.h"
#include "nxrt/own_takeover.h"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";
constexpr uint32_t kKept = 64, kSettled = 16;   // frames. The render thread is a few behind the game, never this many
constexpr uint32_t kHeld = 10;                  // so many frames in a row make a change: a cut or a load must not fill the log
constexpr uint32_t kReport = 300;
constexpr uint32_t kSumAgain = 10;              // reports, after which the sum is told again although not one more was missed: it says how many frames there were

std::array<std::atomic<uint64_t>, kKept> g_said;   // the frame's number + 1, then in the low byte what was said of it
constexpr uint64_t pack(uint32_t frame, Shown what) { return (uint64_t{frame} + 1) << 8 | static_cast<uint8_t>(what); }

struct Counts {
    std::mutex mutex;
    bool wanted = false;
    uint32_t since = 0;                         // the frame from which on ours was wanted
    std::array<uint32_t, static_cast<size_t>(Shown::Count)> n = {};
    uint32_t frames = 0;
    Shown told = Shown::Count, now = Shown::Count;   // the last one the log knows of, and what the last frames were
    uint32_t held = 0;
    std::array<uint64_t, static_cast<size_t>(Shown::Count)> all = {};   // since the start, all the time that ours was wanted
    uint64_t missed = UINT64_MAX;               // of those, as the log knows it. It is told once in any case, so that none is told from not counted
    uint32_t silent = 0;                        // for so many reports the sum was not told
} g_counts;

bool of_games(size_t i) { return i < static_cast<size_t>(Shown::Black) || i == static_cast<size_t>(Shown::Covered); }

// One line that says of a whole run how often the game had a 3D scene and its own picture of it was shown. The last one counts.
void tell_all(Counts& c) {
    const auto n = [&](Shown s) { return c.all[static_cast<size_t>(s)]; };
    uint64_t scenes = 0, missed = 0;
    std::string why;
    for (size_t i = 0; i < c.all.size(); ++i) {
        const Shown s = static_cast<Shown>(i);
        if (!c.all[i] || s == Shown::Nothing || s == Shown::No3D || s == Shown::Held || s == Shown::Kept || s == Shown::Empty) continue;
        scenes += c.all[i];
        if (!of_games(i)) continue;
        missed += c.all[i];
        why += (why.empty() ? ": " : ", ") + std::string(shown_name(s)) + " " + std::to_string(c.all[i]);
    }
    if (missed == std::exchange(c.missed, missed) && ++c.silent < kSumAgain) return;
    c.silent = 0;
    NXLOG_I(kTag, "3D scenes since the start: the game's picture in %llu of %llu frames%s; not counted: %llu with nothing in the scene",
            static_cast<unsigned long long>(missed), static_cast<unsigned long long>(scenes), why.c_str(), static_cast<unsigned long long>(n(Shown::Empty)));
}

const char* view_name() { return view() == View::Split ? "split" : "own"; }
}  // namespace

const char* shown_name(Shown what) {
    switch (what) {
        case Shown::Nothing: return "no render graph ran";
        case Shown::No3D: return "no 3D scene";
        case Shown::NoPlace: return "a 3D scene without a place for ours";
        case Shown::Marked: return "the place for ours was not reached";
        case Shown::Refused: return "the graph was taken back";
        case Shown::Held: return "a kept picture of the game's";
        case Shown::Empty: return "nothing is in the 3D scene";
        case Shown::Unsure: return "a 3D scene without solid things, not read in full";
        case Shown::NotRead: return "no world of ours was read";
        case Shown::NoRecording: return "no command recording to mark";
        case Shown::Unreadable: return "the graph could not be read";
        case Shown::Changed: return "the graph changed while it ran";
        case Shown::AfterFinished: return "a pass works on the finished picture";
        case Shown::HiddenGround: return "the hidden ground could not be covered";
        case Shown::Views: return "more than one view";
        case Shown::CannotGoIn: return "transform feedback at the place for ours";
        case Shown::NoTarget: return "no target for ours";
        case Shown::OtherShape: return "another shape";
        case Shown::Late: return "the place for ours came a frame late";
        case Shown::Second: return "a second scene in the frame";
        case Shown::Starting: return "ours is not ready yet";
        case Shown::NotDrawn: return "ours could not be drawn";
        case Shown::Black: return "black";
        case Shown::Left: return "what the image held before";
        case Shown::Older: return "an older picture of ours";
        case Shown::Again: return "our last picture again";
        case Shown::StoodIn: return "our last picture stood in";
        case Shown::Kept: return "our kept picture";
        case Shown::Covered: return "the game's scene went over ours";
        case Shown::Dropped: return "the commands with ours were thrown away";
        case Shown::Ours: return "ours";
        default: return "unknown";
    }
}

Shown why_none(const FrameScene* scene) { return !scene ? Shown::NotRead : scene->empty ? Shown::Empty : scene->unsure ? Shown::Unsure : Shown::NotRead; }

void shown(uint32_t frame, Shown what) {
    std::atomic<uint64_t>& at = g_said[frame % kKept];
    const uint64_t mine = pack(frame, what);        // an older frame's is less, and so is what counts less
    uint64_t old = at.load(std::memory_order_relaxed);
    while (old < mine && !at.compare_exchange_weak(old, mine, std::memory_order_relaxed)) {}
}

Shown shown_in(uint32_t frame) {
    const uint64_t v = g_said[frame % kKept].load(std::memory_order_relaxed);
    return v >> 8 == uint64_t{frame} + 1 ? static_cast<Shown>(v & 0xff) : Shown::Nothing;
}

void count_shown(uint32_t frame) {
    Counts& c = g_counts;
    std::lock_guard<std::mutex> lk(c.mutex);
    if (!wanted()) {
        c.wanted = false;
        return;
    }
    if (!std::exchange(c.wanted, true)) {
        c.since = frame + 1;                        // this one was begun before
        c.told = c.now = Shown::Count;
        c.held = 0;
        c.n = {};
        c.frames = 0;
    }
    if (frame < c.since + kSettled) return;
    const Shown s = shown_in(frame - kSettled);
    c.held = s == c.now ? c.held + 1 : 1;
    c.now = s;
    if (c.held == kHeld && s != c.told) {
        c.told = s;
        if (s == Shown::Ours) NXLOG_I(kTag, "showing: %s, and our picture is up", view_name());
        else if (s >= Shown::Black) NXLOG_I(kTag, "showing: %s, but no new picture is up: %s", view_name(), shown_name(s));
        else NXLOG_I(kTag, "showing: %s, but the game's picture is up: %s", view_name(), shown_name(s));
    }
    ++c.n[static_cast<size_t>(s)];
    ++c.all[static_cast<size_t>(s)];
    if (++c.frames < kReport) return;
    const uint32_t ours = c.n[static_cast<size_t>(Shown::Ours)];
    uint32_t theirs = 0, neither = 0;
    std::string why, what;
    for (size_t i = 0; i < c.n.size(); ++i) {
        if (!c.n[i] || i == static_cast<size_t>(Shown::Ours)) continue;
        const bool games = of_games(i);
        (games ? theirs : neither) += c.n[i];
        std::string& list = games ? why : what;
        list += (list.empty() ? ": " : ", ") + std::string(shown_name(static_cast<Shown>(i))) + " " + std::to_string(c.n[i]);
    }
    NXLOG_I(kTag, "whose picture was shown: ours in %u of %u frames, the game's in %u%s%s", ours, c.frames, theirs, why.c_str(),
            neither ? ("; no new one in " + std::to_string(neither) + what).c_str() : "");
    tell_all(c);
    c.n = {};
    c.frames = 0;
}

}  // namespace nxrt::own
